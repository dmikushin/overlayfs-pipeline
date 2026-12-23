// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder create/release/remove and the idle reaper. Goldens are the format
// corpus. Kill points are a fresh exec of wscore_lifecycle_child; recovery
// runs in this process with no KILL_AT, and every mount is stopped here.

#include "core/folder_lifecycle.hpp"
#include "core/folder_rechain.hpp"
#include "core/journal_points.hpp"
#include "core/overlay_base.hpp"
#include "core/reaper.hpp"
#include "core/folder_repo.hpp"

#include "core/json_go.hpp"
#include "server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <linux/sched.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <fstream>
#include <future>
#include <set>
#include <sstream>

#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
#endif
#ifndef WS_LIFECYCLE_CHILD
#error "WS_LIFECYCLE_CHILD"
#endif
#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR"
#endif

namespace {

std::string slurp(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string golden_body(const std::string &name) {
    const std::string raw = ws::test::read_file(std::string(WS_FORMATS_DIR) + "/" + name + ".golden");
    EXPECT_FALSE(raw.empty()) << name;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const auto nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

int run_argv(const std::vector<std::string> &args) {
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        std::vector<char *> argv;
        for (const std::string &arg : args) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(args[0].c_str(), argv.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

std::string git_commit(const std::string &repo) {
    EXPECT_EQ(run_argv({"/usr/bin/git", "init", "-q", repo}), 0);
    EXPECT_EQ(run_argv({"/usr/bin/git", "-C", repo, "config", "user.email", "t@example"}), 0);
    EXPECT_EQ(run_argv({"/usr/bin/git", "-C", repo, "config", "user.name", "t"}), 0);
    {
        std::ofstream out(repo + "/f");
        out << "x\n";
    }
    EXPECT_EQ(run_argv({"/usr/bin/git", "-C", repo, "add", "f"}), 0);
    EXPECT_EQ(run_argv({"/usr/bin/git", "-C", repo, "commit", "-q", "-m", "m"}), 0);
    int pipes[2];
    EXPECT_EQ(::pipe(pipes), 0);
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        ::dup2(pipes[1], 1);
        ::close(pipes[0]);
        ::close(pipes[1]);
        ::execl("/usr/bin/git", "git", "-C", repo.c_str(), "rev-parse", "HEAD", nullptr);
        ::_exit(127);
    }
    ::close(pipes[1]);
    std::string out;
    char buf[64];
    while (true) {
        const ssize_t n = ::read(pipes[0], buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipes[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

struct Fixture {
    ws::test::TempDir dir;
    ws::Layout layout;
    ws::SnapshotStore store;
    ws::PluginServer plugin;
    std::string folders;
    std::string generation = "ov.1.dir-1";

    std::string config_path;

    explicit Fixture(const std::string &name) : dir() {
        layout.root = dir(name + "/snaps");
        layout.state = dir(name + "/state");
        layout.projects = dir(name + "/projects");
        layout.control = dir("control.sock");
        folders = dir(name + "/folders");
        config_path = dir("config.json");
        std::filesystem::create_directories(layout.root);
        std::filesystem::create_directories(layout.state);
        std::filesystem::create_directories(layout.projects);
        std::filesystem::create_directories(folders);
        {
            std::ofstream file(config_path);
            file << "{\"root\":\"" << layout.root << "\",\"state\":\"" << layout.state << "\",\"view\":\""
                 << dir(name + "/view") << "\",\"projects\":\"" << layout.projects << "\",\"socket\":\""
                 << dir("plugin.sock") << "\",\"control\":\"" << layout.control << "\",\"log_file\":\""
                 << dir("audit.jsonl")
                 << "\",\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,"
                    "\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,"
                    "\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,"
                    "\"readonly_plugin_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\","
                    "\"project_paths\":[\"/source\"],\"fuse_overlayfs\":\""
                 << WS_FUSE_BIN << "\"}\n";
        }
        EXPECT_TRUE(plugin.start(dir("plugin.sock"))) << "the recovery plugin endpoint";
        auto opened = ws::SnapshotStore::open_meta(layout.root);
        EXPECT_TRUE(opened) << (opened ? "" : opened.error().text);
        if (opened) {
            store = std::move(*opened);
        }
        auto prepared = store.prepare("v1", "");
        EXPECT_TRUE(prepared) << (prepared ? "" : prepared.error().text);
        auto committed = store.commit(generation, "v1");
        EXPECT_TRUE(committed) << (committed ? "" : committed.error().text);
        record_version(generation, 1);
    }

    /// An up's durable effect, in overlayUp's order: the record, then the tar
    /// (not this test's concern), then the seed's commit, then the version.
    void record_version(const std::string &key, int n) {
        ws::OverlayConfig cfg = overlay_cfg();
        ws::OverlayVersions versions;
        versions.versions_null = false;
        versions.versions.push_back({n, key, "", 0});
        auto saved = ws::save_overlay_versions(cfg, "ov", versions);
        EXPECT_TRUE(saved) << (saved ? "" : saved.error().to_string());
    }

    void commit_version(const std::string &key, int n) {
        auto prepared = store.prepare("v" + std::to_string(n), "");
        EXPECT_TRUE(prepared) << (prepared ? "" : prepared.error().text);
        auto committed = store.commit(key, "v" + std::to_string(n));
        EXPECT_TRUE(committed) << (committed ? "" : committed.error().text);
        record_version(key, n);
    }

    ws::OverlayConfig overlay_cfg() {
        ws::OverlayConfig cfg;
        cfg.layout = layout;
        return cfg;
    }

    ~Fixture() {
        plugin.stop();
        store.close();
        (void)ws::unmount_quiet(folders + "/f1/tree");
        (void)ws::unmount_quiet(folders + "/f1.repo/f1.git");
    }

    ws::LifecycleWorld world() {
        ws::LifecycleWorld out;
        out.layout = layout;
        out.folders_dir = folders;
        out.fuse_bin = WS_FUSE_BIN;
        out.snaps = &store;
        out.plugin_socket = dir("plugin.sock");
        out.plugin_timeout_seconds = 1;
        out.check_linger = true;
        out.config_path = config_path;
        out.self_path = WS_CONTROL;
        // Above zero, so an up lock this create does not release shows up as a
        // wait here, not as a silent one-try success (lock_timeout 0 is Go's
        // upLock, not upLockWithin).
        out.lock_timeout = std::chrono::milliseconds{5000};
        return out;
    }

    void write_world(const std::string &extra = {}) {
        std::ofstream out(dir.path() + "/world.txt");
        out << "root=" << layout.root << "\n";
        out << "state=" << layout.state << "\n";
        out << "folders=" << folders << "\n";
        out << "fuse=" << WS_FUSE_BIN << "\n";
        out << "config=" << config_path << "\n";
        out << "self=" << WS_CONTROL << "\n";
        out << "id=f1\n";
        out << "project=ov\n";
        out << "path=/src/tree\n";
        out << "uid=" << ::getuid() << "\n";
        out << "gid=" << ::getgid() << "\n";
        out << "generation=" << generation << "\n";
        out << "snaps=" << dir.path() << "/" << std::filesystem::path(layout.root).parent_path().filename().string()
            << "/snaps\n";
        out << extra;
    }
};

ws::FolderCreateSpec overlay_spec() {
    ws::FolderCreateSpec spec;
    spec.project = "ov";
    spec.id = "f1";
    spec.kind = "overlay";
    spec.path_in_container = "/src/tree";
    spec.owner_uid = static_cast<int>(::getuid());
    spec.owner_gid = static_cast<int>(::getgid());
    spec.max_upper_bytes = 1 << 20;
    spec.trash_max_bytes = 1 << 20;
    spec.created = "2026-12-08T10:00:00Z";
    // Deliberately not the base's current version: folder_create must not read
    // it for an overlay base. It pins the base's current version under the
    // base's up lock (pinOverlayFolder), so a stale one here would show up.
    spec.generation = "ov.1.dir-0-stale";
    return spec;
}

int exec_child(const std::string &mode, const std::string &root, const std::string &point) {
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!ws::test::set_parent_death_signal(ws::test::kChildDeathSignal) || ::getppid() != parent) {
            ::_exit(127);
        }
        if (!point.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point.c_str(), 1);
        }
        const char *argv[] = {WS_LIFECYCLE_CHILD, mode.c_str(), root.c_str(), nullptr};
        ::execv(WS_LIFECYCLE_CHILD, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return -WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}

std::vector<std::string> family_points(std::string_view family) {
    std::vector<std::string> out;
    std::istringstream lines(ws::format_journal_points());
    std::string line;
    const std::string prefix = std::string(family) + "\t";
    while (std::getline(lines, line)) {
        if (line.rfind(prefix, 0) == 0) {
            const auto tab = line.find('\t', prefix.size());
            out.push_back(line.substr(prefix.size(), tab - prefix.size()));
        }
    }
    return out;
}

bool mount_gone(const std::string &mountpoint) {
    const std::string table = slurp("/proc/self/mountinfo");
    return table.find(mountpoint) == std::string::npos;
}

} // namespace

TEST(FolderLifecycle, RecordGoldensRoundTrip) {
    for (const char *name : {"folder-record", "folder-record-minimal", "folder-record-overlay"}) {
        SCOPED_TRACE(name);
        const std::string body = golden_body(name);
        auto parsed = ws::parse_folder_record_json(body, name);
        ASSERT_TRUE(parsed) << parsed.error().to_string();
        ws::test::TempDir dir;
        ws::Layout layout;
        layout.state = dir("state");
        std::filesystem::create_directories(layout.state);
        ASSERT_TRUE(ws::save_folder(layout, *parsed));
        EXPECT_EQ(slurp(ws::folder_record_file(layout, parsed->id)), body);
    }
    const std::string created = golden_body("folder-create-journal");
    auto record = ws::parse_folder_record_json(created, "folder-create-journal");
    ASSERT_TRUE(record) << record.error().to_string();
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state);
    ASSERT_TRUE(ws::write_folder_create_journal(layout, *record));
    EXPECT_EQ(slurp(ws::folder_create_path(layout, record->id)), created);
    ASSERT_TRUE(ws::write_folder_remove_journal(layout, *record));
    const std::string removed = golden_body("folder-remove-journal");
    auto removed_record = ws::parse_folder_record_json(removed, "folder-remove-journal");
    ASSERT_TRUE(removed_record);
    ws::Layout layout2 = layout;
    ASSERT_TRUE(ws::write_folder_remove_journal(layout2, *removed_record));
    EXPECT_EQ(slurp(ws::folder_remove_path(layout2, removed_record->id)), removed);
}

TEST(FolderLifecycle, JobLockIsOutsideTheFolderNamespace) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    const std::vector<std::string> ids = {"x", "job-x", "job-job-x", "a" + std::string(46, 'z'), "a-x", "x-a"};
    std::vector<ws::FolderLock> held;
    for (const std::string &id : ids) {
        const std::string job = ws::folder_job_lock_path(layout, id);
        EXPECT_FALSE(std::filesystem::path(job).filename().string().starts_with("folder-")) << job;
        for (const std::string &other : ids) {
            EXPECT_NE(job, ws::folder_lock_path(layout, other)) << id << " vs " << other;
        }
        auto job_lock = ws::lock_folder_job(layout, id, std::chrono::milliseconds{0});
        ASSERT_TRUE(job_lock) << job_lock.error().to_string();
        auto folder_lock = ws::lock_folder(layout, id, std::chrono::milliseconds{0});
        ASSERT_TRUE(folder_lock) << folder_lock.error().to_string();
        held.push_back(std::move(*job_lock));
        held.push_back(std::move(*folder_lock));
    }
    auto again = ws::lock_folder_job(layout, "job-x", std::chrono::milliseconds{0});
    EXPECT_FALSE(again);
}

// saveFolder (folder.go:272) writes json.MarshalIndent(r, "", " ") plus one
// newline. The rechain and restore job units save through
// save_folder_record, which must write those same bytes: a reader that holds
// a daemon's record and a job unit's compares them as one form. Measured on
// d3e60a8: save_folder_record wrote compact JSON with no newline.
TEST(FolderLifecycle, RecordBytesAreSaveFolderBytes) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    ws::FolderRecord record;
    record.id = "f1";
    record.project = "p";
    record.kind = "git";
    record.git = ws::FolderGit{};
    record.git->repo = "/r/f1.git";
    record.git->canonical = "/c.git";
    record.git->base = "b1";
    record.git->empty_hooks = "/r/hooks";
    record.generation = "g1";
    record.view = "folder-f1-1";
    record.views = 1;
    record.store = "/s";
    record.created = "2026-12-08T10:00:00Z";
    record.pending = ws::FolderPending{"restore", {}, "b2", "b1", {}};
    auto saved = ws::save_folder_record(layout, record);
    ASSERT_TRUE(saved) << (saved ? "" : saved.error().to_string());
    const std::string got = ws::test::read_file(ws::folder_record_file(layout, "f1"));
    // json.MarshalIndent of the same struct: the compact Marshal, indented,
    // then the newline append(data, '\n') adds.
    auto parsed = ws::json::parse(ws::folder_record_compact_json(record));
    ASSERT_TRUE(parsed) << (parsed ? "" : parsed.error());
    const std::string want = parsed->dump_indent("", " ") + "\n";
    EXPECT_EQ(got, want) << "the job unit writes saveFolder's bytes";
    // The same statement, said on the shape a compact writer fails: the top
    // line is `{`, the first body line starts with one space, and the last
    // byte is the newline alone.
    EXPECT_EQ(got.rfind("{\n \"id\": \"f1\"", 0), 0u) << got.substr(0, 40);
    EXPECT_EQ(got.back(), '\n');
    // The whole struct survives the parse: a job unit rereads its pending.
    auto reread = ws::load_folder_record(layout, "f1");
    ASSERT_TRUE(reread) << (reread ? "" : reread.error().to_string());
    ASSERT_TRUE(reread->pending);
    EXPECT_EQ(reread->pending->base, "b2");
}

TEST(FolderLifecycle, RecordWithoutGitIsRefusedForAGitKind) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    ws::FolderRecord record;
    record.id = "f1";
    record.project = "p";
    record.kind = "git";
    record.generation = "g";
    record.view = "folder-f1-1";
    record.views = 1;
    record.mount = "/m";
    record.parent = "/p";
    record.path_in_container = "/src";
    record.store = "/s";
    record.created = "2026-12-08T10:00:00Z";
    ASSERT_TRUE(ws::save_folder(layout, record));
    auto loaded = ws::load_folder(layout, "f1");
    ASSERT_FALSE(loaded);
    EXPECT_NE(loaded.error().to_string().find("no \"git\" object"), std::string::npos);
    record.kind = "overlay";
    ASSERT_TRUE(ws::save_folder(layout, record));
    auto overlay = ws::load_folder(layout, "f1");
    ASSERT_TRUE(overlay) << overlay.error().to_string();
    EXPECT_FALSE(overlay->git);
    record.kind = "nope";
    record.git = ws::FolderGit{};
    ASSERT_TRUE(ws::save_folder(layout, record));
    // loadFolder does not judge the kind: Go's loadFolder has no such check,
    // and `status` prints the view of a record of another kind (e.g. cache).
    auto unknown = ws::load_folder(layout, "f1");
    ASSERT_TRUE(unknown) << (unknown ? "" : unknown.error().to_string());
    EXPECT_EQ(unknown->kind, "nope");
}

TEST(FolderLifecycle, RandomHexFailsLoudlyOnAShortRead) {
    auto failed = ws::random_hex(4, "/dev/null");
    ASSERT_FALSE(failed);
    EXPECT_NE(failed.error().to_string().find("crypto/rand failed"), std::string::npos);
    EXPECT_EQ(failed.error().to_string().find("00000000"), std::string::npos);
    auto ok = ws::random_hex(4);
    ASSERT_TRUE(ok) << ok.error().to_string();
    EXPECT_EQ(ok->size(), 8u);
    EXPECT_NE(*ok, "00000000");
}

TEST(FolderLifecycle, CreateRefusesAnEmptyPath) {
    ws::FolderCreateSpec spec = overlay_spec();
    spec.path_in_container.clear();
    ws::LifecycleWorld world;
    world.check_linger = false;
    auto ran = ws::folder_create(world, spec);
    ASSERT_FALSE(ran);
    EXPECT_EQ(ran.error().to_string(),
              "project ov declares no path: a folder stands on its source snapshots");
}

TEST(FolderLifecycle, OverlayCreateRefusesABaseCommit) {
    Fixture fixture("base");
    auto world = fixture.world();
    auto spec = overlay_spec();
    spec.base = std::string(40, 'a');
    auto ran = ws::folder_create(world, spec);
    ASSERT_FALSE(ran);
    EXPECT_NE(ran.error().to_string().find("overlay base"), std::string::npos);
}

// pinOverlayFolder waits on the base's up lock for upLockWithin's wait
// (cfg.lockTimeout()) and a busy base is refused with upLockWithin's text. A
// base with no committed version has nothing to pin: the refusal is
// overlayCreateBase's, from folder.go:878, and it comes under that lock.
TEST(FolderLifecycle, OverlayCreateRefusesABaseWithNoVersionYet) {
    Fixture fixture("noversion");
    auto world = fixture.world();
    world.lock_timeout = std::chrono::milliseconds{200};
    ASSERT_TRUE(std::filesystem::remove(ws::overlay_versions_path(fixture.overlay_cfg(), "ov")));
    // A child holds the up lock; it dies at this process's end, so it cannot
    // outlive the test.
    const std::string up = ws::folder_up_lock_path(fixture.layout, "ov");
    int ready[2] = {-1, -1};
    ASSERT_EQ(::pipe(ready), 0);
    const pid_t holder_pid = ::fork();
    ASSERT_GE(holder_pid, 0);
    if (holder_pid == 0) {
        ::close(ready[0]);
        if (!ws::test::set_parent_death_signal(ws::test::kChildDeathSignal)) {
            ::_exit(127);
        }
        // The fixture leaves state/locks to whoever takes the first lock.
        std::filesystem::create_directories(std::filesystem::path(up).parent_path());
        const int fd = ::open(up.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        const int ok = fd >= 0 && ::flock(fd, LOCK_EX) == 0 ? 0 : errno;
        (void)::write(ready[1], &ok, sizeof(ok));
        // A signal (the parent's death signal, if it fires) interrupts pause
        // and returns; the fd stays. Loop here, never back to the flock: a
        // holder that re-entered flock(LOCK_EX) on its own fd would wait on
        // its own lock and never answer the create.
        for (;;) {
            ::pause();
        }
    }
    ::close(ready[1]);
    int holder_errno = -1;
    ASSERT_EQ(::read(ready[0], &holder_errno, sizeof(holder_errno)), static_cast<ssize_t>(sizeof(holder_errno)));
    ::close(ready[0]);
    ASSERT_EQ(holder_errno, 0);
    const auto started = std::chrono::steady_clock::now();
    auto ran = ws::folder_create(world, overlay_spec());
    const auto took = std::chrono::steady_clock::now() - started;
    // The held lock is waited for once, for 200ms. A create that re-entered
    // the wait (the deleted pins list was one more full wait per create) takes
    // a multiple of it; the bound separates that from this machine's noise.
    EXPECT_LT(took, std::chrono::seconds{5}) << "create waited " << took.count() << " for a 200ms lock";
    ASSERT_FALSE(ran) << ran->record.generation;
    EXPECT_EQ(ran.error().to_string(),
              "project ov: another up, down or restore is running (lock project ov (" + up +
                  ") not acquired within 200ms; held by pids " + std::to_string(holder_pid) +
                  "); retry when it is done");
    EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
}

// A folder's create and release leave nothing behind, and the create of a free
// base waits on no lock of its own.
//
// "Waits on no lock" is an event, not a duration. A 5 s wall clock said
// otherwise on 2026-12-17 under -j 32 load: a create of 51.3 s that succeeded,
// correct code (answer 2.63 s). The lock_timeout here is one hour, as in
// OverlayBase.ReclaimSkipsABusyBaseWithoutWaiting: a create that waited its
// own base's up lock for the full timeout -- what the deleted pins list did --
// cannot return inside the 60 s fail-safe below, whatever the disk does. The
// 60 s is a guard against hanging, not the property; no passing run depends on
// its value, and on a fail the future is waited for so its 1 h is paid here
// rather than in the fixture's unwinding.
TEST(FolderLifecycle, OverlayCreateAndReleaseLeaveNothing) {
    Fixture fixture("life");
    auto world = fixture.world();
    // The pin wait only: the create also takes its folder and job locks for
    // lock_timeout, and those are the create's own, not a base's.
    world.lock_wait = std::chrono::hours{1};
    auto fut = std::async(std::launch::async, [&] { return ws::folder_create(world, overlay_spec()); });
    const auto status = fut.wait_for(std::chrono::seconds{60});
    const bool returned = status == std::future_status::ready;
    EXPECT_TRUE(returned) << "create of a free base did not return within 60 s: it waited a lock_timeout";
    auto ran = fut.get();
    ASSERT_TRUE(ran) << (ran ? "" : ran.error().to_string());
    EXPECT_EQ(ran->record.kind, "overlay");
    EXPECT_FALSE(ran->record.git);
    EXPECT_EQ(ran->record.generation, "ov.1.dir-1");
    EXPECT_FALSE(ran->record.lowers.empty());
    EXPECT_FALSE(std::filesystem::exists(ws::folder_create_path(fixture.layout, "f1")));
    EXPECT_TRUE(std::filesystem::exists(ran->record.mount));
    auto released = ws::folder_release(world, static_cast<int>(::getuid()), "f1");
    ASSERT_TRUE(released) << released.error().to_string();
    EXPECT_EQ(*released, "released f1\n");
    EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
    EXPECT_TRUE(mount_gone(fixture.folders + "/f1/tree"));
}

TEST(Reaper, IdleDefaultAndGitClean) {
    EXPECT_EQ(ws::idle_reap_hours(std::nullopt), 24.0);
    EXPECT_EQ(ws::idle_reap_hours(0), 0.0);
    EXPECT_EQ(ws::idle_reap_hours(1.5), 1.5);
    ws::FolderRecord record;
    record.git = ws::FolderGit{};
    auto none = ws::git_clean(record);
    EXPECT_FALSE(none.clean);
    EXPECT_NE(none.reason.find("no shadow"), std::string::npos);
    ws::FolderShadow shadow;
    shadow.clean = false;
    record.git->shadow = shadow;
    EXPECT_FALSE(ws::git_clean(record).clean);
    shadow.clean = true;
    shadow.git_work = {"stash", "notes", "a", "b", "c", "d"};
    record.git->shadow = shadow;
    const auto work = ws::git_clean(record);
    EXPECT_FALSE(work.clean);
    EXPECT_EQ(work.reason, "git state that is work: stash; notes; a; b; c");
    shadow.git_work.clear();
    shadow.ignored_work = {"k"};
    record.git->shadow = shadow;
    EXPECT_FALSE(ws::git_clean(record).clean);
    shadow.ignored_work.clear();
    record.git->shadow = shadow;
    EXPECT_TRUE(ws::git_clean(record).clean);
}

TEST(Reaper, AbandonedTransientSnapshotGoesAndAHeldLeaseStays) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state + "/leases");
    auto store = ws::SnapshotStore::open_meta(dir("snaps"));
    ASSERT_TRUE(store);
    const std::string free_name = "build-" + std::string(32, 'a');
    const std::string held_name = "ckpt-" + std::string(32, 'b') + "-view";
    ASSERT_TRUE(store->prepare(free_name, ""));
    ASSERT_TRUE(store->prepare(held_name, ""));
    const std::string lease = layout.state + "/leases/" + held_name.substr(0, std::string("ckpt-").size() + 32) + ".lease";
    const int fd = ::open(lease.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    const int locked = ::flock(fd, LOCK_EX);
    ASSERT_EQ(locked, 0);
    auto reaped = ws::reap_abandoned_snapshots(*store, layout);
    ASSERT_TRUE(reaped) << reaped.error().text;
    EXPECT_GE(reaped->removed, 1);
    auto gone = store->stat(free_name);
    EXPECT_FALSE(gone);
    auto stayed = store->stat(held_name);
    EXPECT_TRUE(stayed) << (stayed ? "" : stayed.error().text);
    ::flock(fd, LOCK_UN);
    ::close(fd);
    store->close();
}

// Go store.Remove checks ctx.Err before every removal (snapstore.go:570-575).
// Cancelling from the first successful removal therefore leaves all later
// snapshots for a following reaper pass; the Walk itself already enumerated all.
TEST(Reaper, CancellationStopsAtTheNextRemoveCheckpoint) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state + "/leases");
    auto store = ws::SnapshotStore::open_meta(dir("snaps"));
    ASSERT_TRUE(store);
    const std::string first = "build-" + std::string(32, 'a');
    const std::string second = "ckpt-" + std::string(32, 'b');
    ASSERT_TRUE(store->prepare(first, ""));
    ASSERT_TRUE(store->prepare(second, ""));
    std::atomic<bool> cancelled{false};
    auto report = [&](ws::Level level, std::string_view message, std::vector<ws::Attr>) {
        if (level == ws::Level::Info && message == "reaper: removed abandoned transient snapshot") {
            cancelled.store(true);
        }
    };
    auto reaped = ws::reap_abandoned_snapshots(*store, layout, report, &cancelled);
    ASSERT_TRUE(reaped) << reaped.error().text;
    EXPECT_EQ(reaped->removed, 1);
    EXPECT_FALSE(store->stat(first));
    EXPECT_TRUE(store->stat(second));
    store->close();
}

// Go's daemon context cancels the pass after this callback's first removal.
// Its deferred run-finished logger belongs to the unjoined goroutine and is not
// observable after shutdown; the C++ runner must likewise emit no final record.
TEST(Reaper, ShutdownDuringPassOmitsFinishedRecord) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.root = dir("snaps");
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state + "/leases");
    auto store = ws::SnapshotStore::open_meta(layout.root);
    ASSERT_TRUE(store);
    ASSERT_TRUE(store->prepare("build-" + std::string(32, 'a'), ""));
    ASSERT_TRUE(store->prepare("ckpt-" + std::string(32, 'b'), ""));
    store->close();
    std::atomic<int> removed{0};
    std::atomic<int> finished{0};
    ws::SnapshotReaper *reaper = nullptr;
    ws::SnapshotReaper runner(layout, std::chrono::seconds(60),
                              [&](ws::Level, std::string_view message, std::vector<ws::Attr>) {
                                  if (message == "reaper: removed abandoned transient snapshot" && ++removed == 1) {
                                      reaper->cancel();
                                  }
                                  if (message == "reaper: run finished") {
                                      ++finished;
                                  }
                              });
    reaper = &runner;
    runner.start();
    for (int i = 0; i < 200 && removed.load() == 0; ++i) {
        ::usleep(5000);
    }
    runner.stop();
    EXPECT_EQ(removed.load(), 1);
    EXPECT_EQ(finished.load(), 0);
    auto reopened = ws::SnapshotStore::open_meta(layout.root);
    ASSERT_TRUE(reopened);
    EXPECT_FALSE(reopened->stat("build-" + std::string(32, 'a')));
    EXPECT_TRUE(reopened->stat("ckpt-" + std::string(32, 'b')));
    reopened->close();
}

TEST(FolderLifecycle, RecoverOneIdWithoutJournalLocksAndDefers) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state + "/folders");
    ws::LifecycleWorld world;
    world.layout = layout;
    auto locked = ws::recover_folder_journals(world, "leased");
    ASSERT_TRUE(locked) << locked.error().to_string();
    EXPECT_TRUE(std::filesystem::exists(layout.state + "/locks/folder-leased"));

    auto held = ws::lock_folder(layout, "leased", std::chrono::milliseconds{0});
    ASSERT_TRUE(held) << held.error().to_string();
    std::string message;
    std::vector<std::pair<std::string, std::string>> fields;
    world.info_log = [&](std::string_view text,
                         const std::vector<std::pair<std::string, std::string>> &attrs) {
        message = std::string(text);
        fields = attrs;
    };
    auto deferred = ws::recover_folder_journals(world, "leased");
    ASSERT_TRUE(deferred) << deferred.error().to_string();
    EXPECT_EQ(message, "folder recovery deferred: the folder is busy");
    ASSERT_EQ(fields.size(), 2u);
    EXPECT_EQ(fields[0].first, "folder");
    EXPECT_EQ(fields[0].second, "leased");
    EXPECT_EQ(fields[1].first, "error");
    EXPECT_NE(fields[1].second.find("not acquired within 0s"), std::string::npos) << fields[1].second;
}

TEST(FolderLifecycle, RecoveryDialsThePluginSocketEvenWhenEmpty) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    std::filesystem::create_directories(layout.state + "/folders");
    ws::FolderRecord record;
    record.id = "x";
    record.kind = "overlay";
    record.store = dir("store");
    std::filesystem::create_directories(record.store + "/upper");
    std::ofstream(record.store + "/upper/keep") << "keep\n";
    ASSERT_TRUE(ws::write_folder_create_journal(layout, record));
    ws::LifecycleWorld world;
    world.layout = layout;
    auto recovered = ws::recover_folder_journals(world, "x");
    ASSERT_FALSE(recovered);
    EXPECT_NE(recovered.error().to_string().find("plugin socket  is missing or not a socket"), std::string::npos)
        << recovered.error().to_string();
    EXPECT_TRUE(std::filesystem::exists(ws::folder_create_path(layout, "x")));
    EXPECT_TRUE(std::filesystem::exists(record.store + "/upper/keep"));
}

TEST(FolderLifecycle, RecoverRemoveDialsAfterTheFolderJobAndShadowRemoval) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir("state");
    layout.projects = dir("projects");
    layout.control = dir("control.sock");
    std::filesystem::create_directories(layout.state + "/folders");
    std::filesystem::create_directories(layout.projects);
    const std::string config = dir("config.json");
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << dir("snaps") << "\",\"state\":\"" << layout.state << "\",\"view\":\""
             << dir("view") << "\",\"projects\":\"" << layout.projects << "\",\"socket\":\"" << dir("plugin.sock")
             << "\",\"control\":\"" << layout.control << "\",\"log_file\":\"" << dir("audit.jsonl")
             << "\",\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,"
                "\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,"
                "\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,"
                "\"readonly_plugin_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\","
                "\"project_paths\":[\"/source\"],\"fuse_overlayfs\":\""
             << WS_FUSE_BIN << "\"}\n";
    }
    ws::FolderRecord record;
    record.id = "x";
    record.project = "p";
    record.kind = "git";
    record.store = dir("store");
    std::filesystem::create_directories(record.store + "/upper");
    std::ofstream(record.store + "/upper/keep") << "keep\n";
    ws::FolderGit git;
    git.repo = dir("p/folders/x.git");
    record.git = git;
    std::filesystem::create_directories(ws::shadow_repo(record));
    std::ofstream(ws::shadow_repo(record) + "/HEAD") << "ref: refs/heads/main\n";
    std::filesystem::create_directories(ws::git_view_path(record));
    const std::string request_view =
        std::filesystem::path(ws::git_view_path(record)).parent_path().string() + "/x.request-dead.git";
    std::filesystem::create_directories(request_view);
    ASSERT_TRUE(ws::save_folder(layout, record));
    ASSERT_TRUE(ws::write_folder_remove_journal(layout, record));
    ws::LifecycleWorld world;
    world.layout = layout;
    world.config_path = config;
    world.self_path = WS_CONTROL;
    auto recovered = ws::recover_folder_journals(world, "x");
    ASSERT_FALSE(recovered);
    EXPECT_NE(recovered.error().to_string().find("plugin socket  is missing or not a socket"), std::string::npos)
        << recovered.error().to_string();
    // The modified record carries the pending remove the job unit ran, and the
    // job lock the parent probed before the unit.
    EXPECT_NE(ws::test::read_file(ws::folder_record_file(layout, "x")).find("\"pending\": {\n  \"op\": \"remove\""),
              std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_job_lock_path(layout, "x")));
    EXPECT_FALSE(std::filesystem::exists(record.store));
    EXPECT_FALSE(std::filesystem::exists(ws::shadow_repo(record)));
    EXPECT_FALSE(std::filesystem::exists(ws::git_view_path(record)));
    EXPECT_FALSE(std::filesystem::exists(request_view));
    EXPECT_TRUE(std::filesystem::exists(ws::folder_record_file(layout, "x")));
    EXPECT_TRUE(std::filesystem::exists(ws::folder_remove_path(layout, "x")));
}

// folder_shadow.go removeFolder: a view sn.Remove refuses (here it has a
// child, snapshot: failed precondition) is a logger.Warn "folder view not
// removed" with folder, view and error; the record and journal still go.
TEST(FolderLifecycle, RecoverRemoveViewFailureWarnsAndContinues) {
    Fixture fixture("warnview");
    ASSERT_TRUE(fixture.store.prepare("vfilter", ""));
    ASSERT_TRUE(fixture.store.commit("folder-f1-1", "vfilter"));
    ASSERT_TRUE(fixture.store.prepare("childtmp", "folder-f1-1"));
    ASSERT_TRUE(fixture.store.commit("child-1", "childtmp"));
    ws::FolderRecord record;
    record.id = "f1";
    record.project = "ov";
    record.kind = "overlay";
    record.view = "folder-f1-1";
    std::filesystem::create_directories(ws::folder_state_dir(fixture.layout));
    ASSERT_TRUE(ws::save_folder(fixture.layout, record));
    ASSERT_TRUE(ws::write_folder_remove_journal(fixture.layout, record));
    auto world = fixture.world();
    std::string warned;
    std::vector<std::pair<std::string, std::string>> attrs;
    world.warn_log = [&](std::string_view message,
                         const std::vector<std::pair<std::string, std::string>> &fields) {
        warned = std::string(message);
        attrs = fields;
    };
    auto recovered = ws::recover_folder_journals(world, "f1");
    ASSERT_TRUE(recovered) << recovered.error().to_string();
    EXPECT_EQ(warned, "folder view not removed");
    ASSERT_EQ(attrs.size(), 3u);
    EXPECT_EQ(attrs[0], (std::pair<std::string, std::string>{"folder", "f1"}));
    EXPECT_EQ(attrs[1], (std::pair<std::string, std::string>{"view", "folder-f1-1"}));
    EXPECT_EQ(attrs[2].first, "error");
    EXPECT_NE(attrs[2].second.find("has child \"child-1\""), std::string::npos) << attrs[2].second;
    EXPECT_NE(attrs[2].second.find("snapshot: failed precondition"), std::string::npos) << attrs[2].second;
    EXPECT_FALSE(std::filesystem::exists(ws::folder_remove_path(fixture.layout, "f1")));
    EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
    EXPECT_TRUE(fixture.store.stat("folder-f1-1").has_value());
}

TEST(FolderLifecycle, KillPointsConverge) {
    const auto create_points = family_points("folder-create");
    const auto remove_points = family_points("folder-remove");
    ASSERT_EQ(create_points.size(), 5u);
    ASSERT_EQ(remove_points.size(), 4u);
#if !defined(WS_TESTHOOKS)
    GTEST_SKIP() << "the release hook does not die; the testhooks build kills the child";
#endif
    const std::string canon_root_holder;
    (void)canon_root_holder;
    for (const std::string &point : create_points) {
        SCOPED_TRACE(point);
        Fixture fixture("kcreate-" + point);
        const std::string canon = fixture.dir("canon");
        const std::string oid = git_commit(canon);
        ASSERT_EQ(oid.size(), 40u);
        const std::string repo = fixture.dir("private/folders/f1.git");
        const std::string hooks = fixture.dir("private/empty-hooks");
        std::filesystem::create_directories(fixture.dir("private"));
        fixture.write_world("kind=git\nbase=" + oid + "\ngen_commit=" + oid + "\ncanonical=" + canon + "/.git\nrepo=" +
                            repo + "\nhooks=" + hooks + "\n");
        const int status = exec_child("create", fixture.dir.path(), point);
        EXPECT_EQ(status, -SIGKILL) << point;
        auto world = fixture.world();
        std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> logs;
        world.info_log = [&](std::string_view message,
                             const std::vector<std::pair<std::string, std::string>> &attrs) {
            logs.emplace_back(std::string(message), attrs);
        };
        auto recovered = ws::recover_folder_journals(world, "f1");
        EXPECT_TRUE(recovered) << (recovered ? "" : recovered.error().to_string());
        ASSERT_FALSE(logs.empty()) << point;
        EXPECT_EQ(logs.back().first, "folder create recovered: undone") << point;
        EXPECT_EQ(logs.back().second,
                  (std::vector<std::pair<std::string, std::string>>{{"folder", "f1"}}))
            << point;
        EXPECT_FALSE(std::filesystem::exists(ws::folder_create_path(fixture.layout, "f1")));
        EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
        EXPECT_FALSE(std::filesystem::exists(fixture.layout.root + "/folders/f1"));
        EXPECT_TRUE(mount_gone(fixture.folders + "/f1/tree"));
        auto view = fixture.store.stat("folder-f1-1");
        EXPECT_FALSE(view);
    }
    for (std::size_t n = 0; n < remove_points.size(); ++n) {
        const std::string &point = remove_points[n];
        SCOPED_TRACE(point);
        // Short: the control socket below it has a limit of 107 bytes.
        Fixture fixture("k" + std::to_string(n));
        auto world = fixture.world();
        auto created = ws::folder_create(world, overlay_spec());
        ASSERT_TRUE(created) << created.error().to_string();
        (void)ws::stop_folder_daemon(created->record);
        fixture.write_world("kind=overlay\n");
        const int status = exec_child("remove", fixture.dir.path(), point);
        if (point == "folder-remove-job-store") {
            // Go runs this point in the folder-job unit; the request fails and
            // the next recovery pass finishes the removal.
            EXPECT_EQ(status, 1) << point;
        } else {
            EXPECT_EQ(status, -SIGKILL) << point;
        }
        std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> logs;
        world.info_log = [&](std::string_view message,
                             const std::vector<std::pair<std::string, std::string>> &attrs) {
            logs.emplace_back(std::string(message), attrs);
        };
        auto recovered = ws::recover_folder_journals(world, "f1");
        EXPECT_TRUE(recovered) << (recovered ? "" : recovered.error().to_string());
        ASSERT_FALSE(logs.empty()) << point;
        EXPECT_EQ(logs.back().first, "folder removal recovered: finished from its journal") << point;
        EXPECT_EQ(logs.back().second,
                  (std::vector<std::pair<std::string, std::string>>{{"folder", "f1"}}))
            << point;
        EXPECT_FALSE(std::filesystem::exists(ws::folder_remove_path(fixture.layout, "f1")));
        EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
        EXPECT_TRUE(mount_gone(fixture.folders + "/f1/tree"));
    }
}

TEST(FolderLifecycle, ReapRemovesACleanGitFolderAndKeepsADirtyOne) {
    Fixture fixture("reap");
    auto world = fixture.world();
    auto created = ws::folder_create(world, overlay_spec());
    ASSERT_TRUE(created) << created.error().to_string();
    (void)ws::stop_folder_daemon(created->record);
    ws::FolderRecord dirty = created->record;
    dirty.kind = "git";
    dirty.git = ws::FolderGit{};
    dirty.git->repo = fixture.dir("norepo.git");
    dirty.git->shadow = ws::FolderShadow{};
    dirty.git->shadow->clean = false;
    std::filesystem::create_directories(dirty.git->repo);
    std::filesystem::create_directories(dirty.store + "/upper");
    ASSERT_TRUE(ws::save_folder(fixture.layout, dirty));
    world.take_shadow = [](ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };
    auto kept = ws::folder_reap(world, dirty, 25, 24);
    if (!kept) {
        (void)ws::stop_folder_daemon(dirty);
    }
    ASSERT_TRUE(kept) << kept.error().to_string();
    EXPECT_EQ(kept->text.find("kept:"), 0u) << kept->text;
    (void)ws::stop_folder_daemon(dirty);
    dirty.git->shadow->clean = true;
    auto removed = ws::folder_reap(world, dirty, 25, 24);
    ASSERT_TRUE(removed) << removed.error().to_string();
    EXPECT_EQ(removed->text, "removed");
    EXPECT_FALSE(std::filesystem::exists(ws::folder_record_file(fixture.layout, "f1")));
    EXPECT_TRUE(mount_gone(fixture.folders + "/f1/tree"));
}

// A sink that keeps each call, and the line the production session writes for
// it: the session's encoder is what the attributes have to survive, and the
// test then reads the float attributes' bytes out of the JSON.
struct RecordingSink final : ws::AuditRecordSink {
    struct Call {
        ws::Level level = ws::Level::Info;
        std::string message;
        std::vector<ws::Attr> attrs;
    };
    ws::AuditSession *session = nullptr;
    std::vector<Call> calls;
    void record(ws::Level level, std::string_view message, std::vector<ws::Attr> attrs) override {
        if (session != nullptr) {
            session->record(level, message, attrs);
        }
        calls.push_back(Call{level, std::string(message), std::move(attrs)});
    }
};

// The attribute's key and value as the audit line holds them. A string is its
// text, an int its digits, a float encoding/json's text (json_float_text).
std::string attr_value(const ws::Attr &a) {
    switch (a.kind) {
    case ws::Attr::Kind::String:
        return a.text;
    case ws::Attr::Kind::Int:
        return std::to_string(a.i);
    case ws::Attr::Kind::Float:
        return ws::json_float_text(a.f);
    default:
        return "<not a text attribute>";
    }
}

std::vector<std::string> attr_keys(const std::vector<ws::Attr> &attrs) {
    std::vector<std::string> keys;
    for (const ws::Attr &a : attrs) {
        keys.push_back(a.key);
    }
    return keys;
}

// folder_shadow.go's lines after a reap: the kept one carries reason, folder,
// project, owner_uid, idle_reap_hours, idle_hours and the shadow's tip, in
// Go's order; the reaped one carries the same plus shadow_repo and proof. The
// session is the writer, so the float bytes in the file are the contract.
TEST(FolderLifecycle, ReapWritesGoAuditLines) {
    ws::test::TempDir dir;
    Fixture fixture("reap-audit");
    ws::LifecycleWorld world = fixture.world();
    auto created = ws::folder_create(world, overlay_spec());
    ASSERT_TRUE(created) << created.error().to_string();
    (void)ws::stop_folder_daemon(created->record);

    ws::FolderRecord folder = created->record;
    folder.kind = "git";
    folder.git = ws::FolderGit{};
    folder.git->repo = fixture.dir("norepo.git");
    folder.git->shadow = ws::FolderShadow{};
    folder.git->shadow->commit = "0123456789abcdef0123456789abcdef01234567";
    folder.git->shadow->clean = false;
    folder.build_dirs = {"build", ".cache"};
    std::filesystem::create_directories(folder.git->repo);
    std::filesystem::create_directories(folder.store + "/upper");
    ASSERT_TRUE(ws::save_folder(fixture.layout, folder));
    world.take_shadow = [](ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };

    ws::LogConfig cfg;
    cfg.log_file = dir("log") + "/audit.jsonl";
    cfg.state_dir = dir("state");
    auto session = ws::AuditSession::open(cfg, "corpus");
    ASSERT_TRUE(session) << session.error().to_string();

    // 25.5 and 24.0 are exact in binary64: Go writes 25.5 and 24, and
    // std::to_string would have written 25.500000 and 24.000000.
    RecordingSink sink;
    sink.session = session->get();
    auto kept = ws::folder_reap(world, folder, 25.5, 24.0, &sink);
    if (!kept) {
        (void)ws::stop_folder_daemon(folder);
    }
    ASSERT_TRUE(kept) << kept.error().to_string();
    EXPECT_EQ(kept->text, "kept: uncommitted changes (index or working tree differ from HEAD, untracked files "
                          "included)");
    ASSERT_EQ(sink.calls.size(), 1u);
    {
        const RecordingSink::Call &call = sink.calls[0];
        EXPECT_EQ(call.level, ws::Level::Info);
        EXPECT_EQ(call.message, "folder reaper: idle folder kept");
        EXPECT_EQ(attr_keys(call.attrs), (std::vector<std::string>{"folder", "project", "owner_uid", "idle_hours",
                                                                   "idle_reap_hours", "reason", "shadow"}));
        EXPECT_EQ(attr_value(call.attrs[0]), "f1");
        EXPECT_EQ(attr_value(call.attrs[1]), "ov");
        EXPECT_EQ(attr_value(call.attrs[2]), std::to_string(::getuid()));
        EXPECT_EQ(attr_value(call.attrs[3]), "25.5");
        EXPECT_EQ(attr_value(call.attrs[4]), "24");
        EXPECT_EQ(attr_value(call.attrs[5]),
                  "uncommitted changes (index or working tree differ from HEAD, untracked files included)");
        EXPECT_EQ(attr_value(call.attrs[6]), "0123456789abcdef0123456789abcdef01234567");
        EXPECT_EQ(call.attrs[3].kind, ws::Attr::Kind::Float);
        EXPECT_EQ(call.attrs[4].kind, ws::Attr::Kind::Float);
    }

    (void)ws::stop_folder_daemon(folder);
    folder.git->shadow->clean = true;
    auto removed = ws::folder_reap(world, folder, 25.5, 24.0, &sink);
    ASSERT_TRUE(removed) << removed.error().to_string();
    EXPECT_EQ(removed->text, "removed");
    ASSERT_EQ(sink.calls.size(), 2u);
    {
        const RecordingSink::Call &call = sink.calls[1];
        EXPECT_EQ(call.level, ws::Level::Info);
        EXPECT_EQ(call.message, "folder reaped");
        EXPECT_EQ(attr_keys(call.attrs),
                  (std::vector<std::string>{"folder", "project", "owner_uid", "idle_hours", "idle_reap_hours",
                                            "shadow", "shadow_repo", "proof"}));
        EXPECT_EQ(attr_value(call.attrs[0]), "f1");
        EXPECT_EQ(attr_value(call.attrs[1]), "ov");
        EXPECT_EQ(attr_value(call.attrs[2]), std::to_string(::getuid()));
        EXPECT_EQ(attr_value(call.attrs[3]), "25.5");
        EXPECT_EQ(attr_value(call.attrs[4]), "24");
        EXPECT_EQ(attr_value(call.attrs[5]), "0123456789abcdef0123456789abcdef01234567");
        EXPECT_EQ(attr_value(call.attrs[6]), ws::shadow_repo(folder));
        EXPECT_EQ(attr_value(call.attrs[7]), "clean; no ignored work outside build:.cache");
    }
    EXPECT_FALSE(ws::load_folder(fixture.layout, "f1"));
    EXPECT_TRUE(mount_gone(fixture.folders + "/f1/tree"));

    // The bytes the session writes: the attributes' order and the float
    // numbers as they are, not quoted.
    sink.session = nullptr; // the lines are queued already; the file is read below
    (*session)->flush();
    session->reset();
    const std::string logged = ws::test::read_file(cfg.log_file);
    EXPECT_NE(logged.find("\"msg\":\"folder reaper: idle folder kept\",\"component\":\"workspaced\""), std::string::npos)
        << logged;
    EXPECT_NE(logged.find("\"folder\":\"f1\",\"project\":\"ov\",\"owner_uid\":" + std::to_string(::getuid()) +
                          ",\"idle_hours\":25.5,\"idle_reap_hours\":24,\"reason\":\"uncommitted changes"),
              std::string::npos)
        << logged;
    EXPECT_NE(logged.find("\"idle_hours\":25.5,\"idle_reap_hours\":24,\"shadow\":\"0123456789abcdef0123456789abcdef01234567\","
                          "\"shadow_repo\":\"" +
                          ws::shadow_repo(folder) + "\",\"proof\":\"clean; no ignored work outside build:.cache\""),
              std::string::npos)
        << logged;
}

// R13: lifecycle_capture_git execs /usr/bin/git. This process's child bind-mounts
// a script there in its own user and mount namespace, then calls that function.
// The script's session is the session the function started.
TEST(FolderLifecycle, GitChildLeadsItsOwnSession) {
    ws::test::TempDir dir;
    const std::string sid_path = dir("sid");
    const std::string shim = dir("shim");
    {
        std::ofstream out(shim);
        out << "#!/usr/bin/python3\n"
            << "import os\n"
            << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n"
            << "print('0123456789abcdef0123456789abcdef01234567')\n";
    }
    ASSERT_EQ(::chmod(shim.c_str(), 0755), 0);
    int report[2] = {-1, -1};
    ASSERT_EQ(::pipe(report), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(report[0]);
        const int rc = static_cast<int>(::syscall(SYS_unshare, CLONE_NEWUSER | CLONE_NEWNS));
        if (rc != 0) {
            const int err = errno;
            (void)::write(report[1], &err, sizeof(err));
            ::_exit(2);
        }
        const int setgroups = ::open("/proc/self/setgroups", O_WRONLY | O_CLOEXEC);
        if (setgroups >= 0) {
            (void)::write(setgroups, "deny", 4);
            ::close(setgroups);
        }
        if (::mount(shim.c_str(), "/usr/bin/git", nullptr, MS_BIND, nullptr) != 0) {
            const int err = errno;
            (void)::write(report[1], &err, sizeof(err));
            ::_exit(3);
        }
        auto got = ws::lifecycle_capture_git({"-C", "/", "rev-parse", "HEAD"});
        if (!got) {
            const int err = got.error().errno_value;
            (void)::write(report[1], &err, sizeof(err));
            ::_exit(4);
        }
        const int ok = 0;
        (void)::write(report[1], &ok, sizeof(ok));
        ::_exit(0);
    }
    ::close(report[1]);
    int child_errno = -1;
    const ssize_t n = ::read(report[0], &child_errno, sizeof(child_errno));
    ::close(report[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_EQ(n, static_cast<ssize_t>(sizeof(child_errno))) << "child wrote no errno";
    ASSERT_EQ(child_errno, 0) << "namespace child failed errno " << child_errno << " status " << status;
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    std::ifstream sid_in(sid_path);
    long sid = -1;
    sid_in >> sid;
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    EXPECT_GT(sid, 0);
    EXPECT_NE(sid, self);
}
