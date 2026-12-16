// SPDX-License-Identifier: GPL-2.0-or-later
//
// Journal bytes against tests/formats (README normalization inverted: the
// golden body, with /corpus and <volatile:pid> substituted, is what the
// writer must emit). Recovery order is the list copied from journal.go:51-62,
// not from kRecoveryOrder, so the two cannot drift by sharing a constant.
// The atomic-temp sweep's predicate is Go's: age >= time.Minute and
// atomicTempName, regular files only, only in the directories journal.go
// lists.

#include <type_traits>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/journal.hpp"
#include "core/journal_folder.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_SELF
#error "WS_SELF: the path of the wscore_tests binary of this configuration"
#endif

namespace {

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t at = text.find(from, i);
        if (at == std::string::npos) {
            out.append(text.substr(i));
            break;
        }
        out.append(text.substr(i, at - i));
        out.append(to);
        i = at + from.size();
    }
    return out;
}

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    EXPECT_TRUE(raw.starts_with("# golden ")) << path;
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

ws::Layout layout_of(const std::string &corpus) {
    ws::Layout layout;
    layout.root = corpus + "/root";
    layout.state = corpus + "/state";
    layout.projects = corpus + "/projects";
    layout.control = corpus + "/run/corpus/control.sock";
    return layout;
}

const char *kFixed = "2026-12-08T10:00:00Z";
const char *kFixedOld = "2026-12-08T09:00:00Z";
constexpr int64_t kNanos = 202612081000000000LL;

ws::FolderRecord full_folder(const std::string &corpus) {
    const std::string parent = corpus + "/folders/fj";
    const std::string priv = corpus + "/projects/private/demo";
    ws::FolderRecord r;
    r.id = "fj";
    r.project = "demo";
    r.owner_uid = 1000;
    r.owner_gid = 1000;
    r.generation = "demo.1.git-0f1e2d3c";
    r.lowers = {"demo.1.git-base", "demo.1.git-mid"};
    r.view = "folder-fj-3";
    r.views = 3;
    r.mount = parent + "/tree";
    r.parent = parent;
    r.path_in_container = "/workspace";
    r.store = corpus + "/root/folders/fj";
    r.max_upper_bytes = 1LL << 30;
    r.trash_max_bytes = 1LL << 28;
    r.created = kFixed;
    r.build_dirs = {"build", "out"};
    r.ignored_work = {"*.key"};
    r.pending = ws::FolderPending{"rechain", {"a.go"}, "0f1e2d3c", "0b0c0d0e", {"demo.1.git-xyz"}};
    r.lost = ws::FolderLost{kFixedOld, "the store's upper is gone", "/store/root/folders/fj"};
    r.restored = ws::FolderRestored{"2026-12-08T09:05:00Z",
                                    "999",
                                    "2026-12-08T08:00:00Z",
                                    "0b0c0d0e",
                                    "0f1e2d3c",
                                    "0f1e2d3c",
                                    2,
                                    {"b.go"},
                                    {"x"},
                                    {"y"}};
    r.lease = ws::FolderLease{42, 1000, 1000, "agent", "2026-12-08T10:01:00Z", kNanos};
    ws::FolderGit git;
    git.base = "0f1e2d3c";
    git.gen_commit = "0f1e2d3c";
    git.head = "0f1e2d3c";
    git.materialized = {"c.go"};
    git.conflicts = {"b.go"};
    git.sent_objects = corpus + "/root/folders/fj/sent.git";
    git.repo = priv + "/folders/fj.git";
    git.repo_parent = parent + "/fj.repo";
    git.repo_mount = parent + "/fj.repo/fj.git";
    git.empty_hooks = priv + "/empty-hooks";
    git.canonical = corpus + "/projects/demo.git";
    git.rechains = 1;
    git.cleaned = ws::FolderCleaned{"0f1e2d3c", 3, 4096};
    git.shadow = ws::FolderShadow{"555",
                                  "2026-12-08T10:02:00Z",
                                  "2026-12-08T10:03:00Z",
                                  kNanos,
                                  true,
                                  {"*.key"},
                                  {"stash"},
                                  "666",
                                  512};
    git.shadow_refused = ws::FolderShadowRefused{"2026-12-08T10:04:00Z", 1LL << 30, 1LL << 30, "cap"};
    git.waiting = ws::FolderWaiting{"2026-12-08T10:05:00Z", "missing objects", kNanos, "0f1e2d3c"};
    git.waiting_rechain = ws::FolderWaiting{"2026-12-08T10:06:00Z", "missing objects", 0, "0f1e2d3c"};
    r.git = std::move(git);
    return r;
}

void expect_file(const std::string &path, const std::string &want) {
    const std::string got = ws::test::read_file(path);
    EXPECT_EQ(got, want) << path;
}

TEST(JournalGoldens, EveryJournalGoldenMatchesTheWriter) {
    ws::test::TempDir dir;
    const std::string corpus = dir.path();
    const ws::Layout layout = layout_of(corpus);
    int matched = 0;

    auto check = [&](const std::string &name, const std::string &path, const std::string &extra_from = {},
                     const std::string &extra_to = {}) {
        std::string want = replace_all(golden_body(name), "/corpus", corpus);
        if (!extra_from.empty()) {
            want = replace_all(want, extra_from, extra_to);
        }
        expect_file(path, want);
        if (ws::test::read_file(path) == want && !want.empty()) {
            ++matched;
        }
    };

    const std::vector<std::string> purge_paths = {corpus + "/projects/demo.git",
                                                  corpus + "/state/ups/demo.json"};
    ASSERT_TRUE(ws::write_purge_journal(layout, "demo", purge_paths).has_value());
    check("purge-journal", ws::purge_journal_path(layout, "demo"));
    auto purge = ws::read_purge_journal(layout, "demo");
    ASSERT_TRUE(purge.has_value()) << purge.error().to_string();
    EXPECT_EQ(purge->project, "demo");
    EXPECT_EQ(purge->paths, purge_paths);

    constexpr int64_t kPid = 4242;
    ASSERT_TRUE(ws::write_up_journal(layout, "demo", kPid).has_value());
    check("up-journal", ws::up_journal_path(layout, "demo"), "<volatile:pid>", std::to_string(kPid));
    auto up = ws::read_up_journal(layout, "demo");
    ASSERT_TRUE(up.has_value()) << up.error().to_string();
    EXPECT_EQ(up->pid, kPid);
    EXPECT_EQ(up->paths, ws::up_rollback_paths(layout, "demo"));

    ASSERT_TRUE(ws::write_release_journal(layout, "demo").has_value());
    check("release-journal", ws::release_journal_path(layout, "demo"));
    auto release = ws::read_release_journal(layout, "demo");
    ASSERT_TRUE(release.has_value());
    EXPECT_EQ(*release, "down\n");

    const std::string partial = corpus + "/root/out.tar.partial-sample";
    ASSERT_TRUE(ws::write_archive_journal(layout, "sample", partial).has_value());
    check("archive-journal", ws::archive_journal_path(layout, "sample"));

    ws::FolderRecord created = full_folder(corpus);
    created.pending.reset();
    ASSERT_TRUE(ws::write_folder_create_journal(layout, created).has_value());
    check("folder-create-journal", ws::folder_create_path(layout, "fj"));
    auto created_back = ws::read_folder_create_journal(layout, "fj");
    ASSERT_TRUE(created_back.has_value()) << created_back.error().to_string();
    EXPECT_EQ(*created_back, created);

    ws::FolderRecord removed = full_folder(corpus);
    ASSERT_TRUE(ws::write_folder_remove_journal(layout, removed).has_value());
    check("folder-remove-journal", ws::folder_remove_path(layout, "fj"));
    auto removed_back = ws::read_folder_remove_journal(layout, "fj");
    ASSERT_TRUE(removed_back.has_value()) << removed_back.error().to_string();
    EXPECT_EQ(*removed_back, removed);

    ws::FolderRechainJournal rechain{"0f1e2d3c", "0b0c0d0e", "demo.1.git-0f1e2d3c", "folder-fj-4",
                                     "folder-fj-3", {"demo.1.git-0f1e2d3c", "demo.1.git-mid"}, kFixed};
    ASSERT_TRUE(ws::write_folder_rechain_journal(layout, "fj", rechain).has_value());
    check("folder-rechain-journal", ws::folder_rechain_path(layout, "fj"));
    ws::FolderRechainJournal minimal{"0f1e2d3c", "0b0c0d0e", "demo.1.git-0f1e2d3c", "folder-fk-2",
                                     "folder-fk-1", {}, kFixed};
    ASSERT_TRUE(ws::write_folder_rechain_journal(layout, "fk", minimal).has_value());
    check("folder-rechain-journal-minimal", ws::folder_rechain_path(layout, "fk"));
    auto minimal_back = ws::read_folder_rechain_journal(layout, "fk");
    ASSERT_TRUE(minimal_back.has_value()) << minimal_back.error().to_string();
    EXPECT_TRUE(minimal_back->lowers.empty());

    ws::FolderRestoreJournal plain{"/store/root/folders/fj", {}};
    ASSERT_TRUE(ws::write_folder_restore_journal(layout, "fj", plain).has_value());
    check("folder-restore-journal", ws::folder_restore_path(layout, "fj"));
    ws::FolderRestoreJournal done{"/store/root/folders/fk", full_folder(corpus).restored};
    ASSERT_TRUE(ws::write_folder_restore_journal(layout, "fk", done).has_value());
    check("folder-restore-journal-restored", ws::folder_restore_path(layout, "fk"));

    EXPECT_EQ(matched, 10);

    // Every journal golden in the corpus is one of the ten this test drove.
    // A new tests/formats/*journal*.golden with no case fails here.
    std::vector<std::string> on_disk;
    for (const auto &entry : std::filesystem::directory_iterator(WS_FORMATS_DIR)) {
        const std::string name = entry.path().filename().string();
        if (name.find("journal") != std::string::npos && name.ends_with(".golden")) {
            on_disk.push_back(name);
        }
    }
    std::sort(on_disk.begin(), on_disk.end());
    const std::vector<std::string> driven = {
        "archive-journal.golden",
        "folder-create-journal.golden",
        "folder-rechain-journal-minimal.golden",
        "folder-rechain-journal.golden",
        "folder-remove-journal.golden",
        "folder-restore-journal-restored.golden",
        "folder-restore-journal.golden",
        "purge-journal.golden",
        "release-journal.golden",
        "up-journal.golden",
    };
    EXPECT_EQ(on_disk, driven);

    ASSERT_TRUE(ws::remove_purge_journal(layout, "demo").has_value());
    auto gone = ws::read_purge_journal(layout, "demo");
    ASSERT_FALSE(gone.has_value());
    EXPECT_EQ(gone.error().errno_value, ENOENT);
    ASSERT_TRUE(ws::remove_release_journal(layout, "demo").has_value());
    ASSERT_TRUE(ws::remove_archive_journal(layout, "sample").has_value());
    ASSERT_TRUE(ws::remove_folder_create_journal(layout, "fj").has_value());
    ASSERT_TRUE(ws::remove_folder_rechain_journal(layout, "fk").has_value());
    ASSERT_TRUE(ws::remove_folder_restore_journal(layout, "fj").has_value());
}

TEST(RecoveryPass, OrderIsJournalGo) {
    // Copied from journal.go:51-62. Not from kRecoveryOrder.
    const std::vector<std::string> go_order = {
        "finishPurges",     "finishArchives",   "finishUps",     "finishReleases",
        "sweepMountPoints", "sweepAtomicTemps", "sweepGitLocks", "sweepIncoming",
        "sweepQuarantines", "recoverFolders",
    };
    EXPECT_EQ(ws::RecoveryPass::order(), go_order);

    std::vector<std::string> seen;
    ws::RecoveryPass pass(ws::Layout{});
    for (const std::string &step : go_order) {
        ASSERT_TRUE(pass.set_hook(step, [&seen, step](const ws::Layout &) { seen.push_back(step); }));
    }
    EXPECT_FALSE(pass.set_hook("not-a-step", [](const ws::Layout &) {}));
    pass.run();
    EXPECT_EQ(seen, go_order);
}

void touch(const std::string &path) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path);
    out << "x";
    ASSERT_TRUE(out.good()) << path;
}

void set_age(const std::string &path, std::chrono::seconds age) {
    timespec now{};
    ASSERT_EQ(::clock_gettime(CLOCK_REALTIME, &now), 0);
    timespec ts = now;
    ts.tv_sec -= static_cast<time_t>(age.count());
    const timespec times[2] = {ts, ts};
    ASSERT_EQ(::utimensat(AT_FDCWD, path.c_str(), times, 0), 0) << path;
}

TEST(Sweep, AtomicTempsOnlyOldGoShapedNamesInGoDirectories) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const auto old_age = ws::kAtomicTempAge + std::chrono::seconds{30};
    const auto young_age = std::chrono::seconds{5};

    const std::string old_temp = layout.state + "/.record.json-12345678";
    const std::string young_temp = layout.state + "/.record.json-87654321";
    const std::string bad_suffix = layout.state + "/.record.json-12ab";
    const std::string no_dot = layout.state + "/record.json-12345678";
    const std::string short_dash = layout.state + "/.-12345678";
    const std::string nested = layout.state + "/other/.record.json-12345678";
    const std::string purge_temp = ws::purge_dir(layout) + "/.demo.json-00000001";
    const std::string mirror = layout.projects + "/demo.modules/sub.git/.config-42";
    const std::string kept_real = layout.state + "/daemon.json";
    const std::string dir_shaped = layout.state + "/.not-a-file-99";

    touch(old_temp);
    touch(young_temp);
    touch(bad_suffix);
    touch(no_dot);
    touch(short_dash);
    touch(nested);
    touch(purge_temp);
    touch(mirror);
    touch(kept_real);
    std::filesystem::create_directories(dir_shaped);

    set_age(old_temp, old_age);
    set_age(young_temp, young_age);
    set_age(bad_suffix, old_age);
    set_age(no_dot, old_age);
    set_age(short_dash, old_age);
    set_age(nested, old_age);
    set_age(purge_temp, old_age);
    set_age(mirror, old_age);
    set_age(kept_real, old_age);

    const auto now = std::chrono::system_clock::now();
    ws::sweep_atomic_temps(layout, now);

    EXPECT_FALSE(std::filesystem::exists(old_temp));
    EXPECT_FALSE(std::filesystem::exists(purge_temp));
    EXPECT_FALSE(std::filesystem::exists(mirror));
    EXPECT_TRUE(std::filesystem::exists(young_temp));
    EXPECT_TRUE(std::filesystem::exists(bad_suffix));
    EXPECT_TRUE(std::filesystem::exists(no_dot));
    EXPECT_TRUE(std::filesystem::exists(short_dash));
    EXPECT_TRUE(std::filesystem::exists(nested)) << "a subdirectory of state is not in Go's list";
    EXPECT_TRUE(std::filesystem::exists(kept_real));
    EXPECT_TRUE(std::filesystem::is_directory(dir_shaped));

    // The registered default of recoveryPass is this sweep, not a no-op.
    touch(old_temp);
    set_age(old_temp, old_age);
    ws::RecoveryPass pass(layout);
    pass.run();
    EXPECT_FALSE(std::filesystem::exists(old_temp));
    // finishPurges is wired (project.cpp): the pass rolls the journal forward,
    // so the path and the journal are gone. The path is under projects, not a
    // host path the journal happens to name.
    const std::string kept = layout.projects + "/kept";
    touch(kept);
    ASSERT_TRUE(ws::write_purge_journal(layout, "demo", {kept}).has_value());
    pass.run();
    EXPECT_FALSE(std::filesystem::exists(kept));
    EXPECT_FALSE(std::filesystem::exists(ws::purge_journal_path(layout, "demo")));
}

TEST(Sweep, IncomingRemovesOnlyOldRegularFiles) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const std::string incoming = layout.projects + "/.incoming";
    const std::string old_file = incoming + "/spool-1";
    const std::string young_file = incoming + "/spool-2";
    const std::string nested = incoming + "/sub/spool-3";
    touch(old_file);
    touch(young_file);
    touch(nested);
    set_age(old_file, ws::kAtomicTempAge + std::chrono::seconds{30});
    set_age(young_file, std::chrono::seconds{5});
    set_age(nested, ws::kAtomicTempAge + std::chrono::seconds{30});

    ws::sweep_incoming(layout, std::chrono::system_clock::now());
    EXPECT_FALSE(std::filesystem::exists(old_file));
    EXPECT_TRUE(std::filesystem::exists(young_file));
    EXPECT_TRUE(std::filesystem::exists(nested));

    ws::Layout no_projects;
    no_projects.state = layout.state;
    ws::sweep_incoming(no_projects, std::chrono::system_clock::now());
    EXPECT_TRUE(std::filesystem::exists(young_file));
}

TEST(JournalWrite, KillMidWriteLeavesOldOrNew) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir.path();
    const std::vector<std::string> old_paths = {"/old/a", "/old/b"};
    const std::string new_path = "/new/only";
    ASSERT_TRUE(ws::write_purge_journal(layout, "demo", old_paths).has_value());
    const std::string path = ws::purge_journal_path(layout, "demo");
    const std::string old_bytes = ws::test::read_file(path);

    ws::test::Exec child(WS_SELF, {"--purge-kill", layout.state, new_path, "atomic-temp"});
    const int status = child.wait();
    const std::string left = ws::test::read_file(path);

    // The new document, computed the same way the child writes it, so "new"
    // is the complete file and not a guess.
    ws::test::TempDir other;
    ws::Layout fresh;
    fresh.state = other.path();
    ASSERT_TRUE(ws::write_purge_journal(fresh, "demo", {new_path}).has_value());
    const std::string new_bytes = ws::test::read_file(ws::purge_journal_path(fresh, "demo"));
    ASSERT_NE(old_bytes, new_bytes);

    EXPECT_TRUE(left == old_bytes || left == new_bytes)
        << "a kill mid journal write left a torn file, not old-or-new";
#if defined(WS_TESTHOOKS)
    // atomic_write's kill point is before the rename, so the kill leaves old.
    EXPECT_EQ(status, -SIGKILL);
    EXPECT_EQ(left, old_bytes);
#else
    EXPECT_EQ(status, 0);
    EXPECT_EQ(left, new_bytes);
#endif
}

std::vector<std::string> dir_names(const std::string &dir) {
    std::vector<std::string> names;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return names;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

void expect_ups(const std::string &dir, const std::vector<std::string> &want) {
    const std::vector<std::string> got = dir_names(dir);
    EXPECT_EQ(got, want) << dir;
    for (const std::string &name : got) {
        EXPECT_FALSE(name.starts_with('.') && ws::atomic_temp_name(name)) << dir << "/" << name;
    }
}

// Kills only this pid. A destructor so an assertion failure does not leave
// the child stopped.
struct ChildPid {
    pid_t pid = -1;
    ~ChildPid() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int status = 0;
            ::waitpid(pid, &status, 0);
        }
    }
    void disarm() { pid = -1; }
};

const char *g_stop_step = nullptr;

void stop_at_step(std::string_view step) {
    if (g_stop_step != nullptr && step == g_stop_step) {
        ::raise(SIGSTOP);
    }
}

void make_rollback_tree(const ws::Layout &layout, const std::string &name) {
    for (const std::string &path : ws::up_rollback_paths(layout, name)) {
        if (path.ends_with(".claim") || path.ends_with(".new")) {
            touch(path);
        } else {
            touch(path + "/marker");
        }
    }
}

TEST(UpJournal, InPlaceWriteHasNoTempAndTruncates) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const std::string ups = ws::up_dir(layout);
    const std::string path = ws::up_journal_path(layout, "demo");

    {
        auto hold = ws::write_up_journal(layout, "demo", 111111111);
        ASSERT_TRUE(hold.has_value()) << hold.error().to_string();
        EXPECT_TRUE(hold->held());
        expect_ups(ups, {"demo.json"});
    }
    // The hold is gone, so the flock is free, and the file is still there
    // (destruction is not endUpJournal). A shorter document must replace it:
    // WriteAt without Truncate would leave the tail of the longer one, and
    // read_up_journal would reject that.
    auto again = ws::write_up_journal(layout, "demo", 1);
    ASSERT_TRUE(again.has_value()) << again.error().to_string();
    expect_ups(ups, {"demo.json"});
    auto read = ws::read_up_journal(layout, "demo");
    ASSERT_TRUE(read.has_value()) << read.error().to_string();
    EXPECT_EQ(read->pid, 1);
    again->end();
    EXPECT_FALSE(std::filesystem::exists(path));
    expect_ups(ups, {});
}

TEST(UpJournal, KillAtEachWriteStepLeavesNoTemp) {
    const char *steps[] = {"dir", "opened", "locked", "truncated", "written", "synced"};
    for (const char *step : steps) {
        ws::test::TempDir dir;
        const ws::Layout layout = layout_of(dir.path());
        const std::string ups = ws::up_dir(layout);
        const std::string path = ws::up_journal_path(layout, "demo");
        ChildPid child;
        child.pid = ::fork();
        ASSERT_GE(child.pid, 0) << step;
        if (child.pid == 0) {
            g_stop_step = step;
            ws::set_up_journal_step_hook(stop_at_step);
            auto hold = ws::write_up_journal(layout, "demo", 7);
            if (!hold) {
                ::_exit(2);
            }
            ::_exit(3);
        }
        int status = 0;
        const pid_t got = ::waitpid(child.pid, &status, WUNTRACED);
        ASSERT_EQ(got, child.pid) << step;
        ASSERT_TRUE(WIFSTOPPED(status)) << step << " status " << status;
        if (std::string(step) == "dir") {
            expect_ups(ups, {});
        } else {
            expect_ups(ups, {"demo.json"});
        }
        if (std::string(step) == "truncated") {
            EXPECT_EQ(std::filesystem::file_size(path), 0u);
        }
        if (std::string(step) == "written" || std::string(step) == "synced") {
            EXPECT_GT(std::filesystem::file_size(path), 0u);
        }
        ASSERT_EQ(::kill(child.pid, SIGKILL), 0);
        int killed = 0;
        ASSERT_EQ(::waitpid(child.pid, &killed, 0), child.pid);
        child.disarm();
        EXPECT_TRUE(WIFSIGNALED(killed));
        EXPECT_EQ(WTERMSIG(killed), SIGKILL);
        if (std::string(step) == "dir") {
            expect_ups(ups, {});
        } else {
            expect_ups(ups, {"demo.json"});
        }
    }
}

TEST(UpJournal, LiveHolderIsLeftAndDeadHolderIsRolledBack) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const std::string ups = ws::up_dir(layout);
    const std::string journal = ws::up_journal_path(layout, "demo");
    make_rollback_tree(layout, "demo");

    int from_child[2] = {-1, -1};
    int to_child[2] = {-1, -1};
    ASSERT_EQ(::pipe(from_child), 0);
    ASSERT_EQ(::pipe(to_child), 0);
    ChildPid child;
    child.pid = ::fork();
    ASSERT_GE(child.pid, 0);
    if (child.pid == 0) {
        ::close(from_child[0]);
        ::close(to_child[1]);
        auto hold = ws::write_up_journal(layout, "demo", 99);
        if (!hold) {
            ::_exit(2);
        }
        const char ready = 'r';
        if (::write(from_child[1], &ready, 1) != 1) {
            ::_exit(4);
        }
        char cmd = 0;
        if (::read(to_child[0], &cmd, 1) != 1) {
            ::_exit(5);
        }
        if (cmd == 'e') {
            hold->end();
        }
        ::_exit(0);
    }
    ::close(from_child[1]);
    ::close(to_child[0]);
    char ready = 0;
    ASSERT_EQ(::read(from_child[0], &ready, 1), 1);
    EXPECT_EQ(ready, 'r');
    expect_ups(ups, {"demo.json"});

    ws::finish_ups(layout, nullptr);
    EXPECT_TRUE(std::filesystem::exists(journal));
    for (const std::string &path : ws::up_rollback_paths(layout, "demo")) {
        EXPECT_TRUE(std::filesystem::exists(path)) << path;
    }
    ws::RecoveryPass pass(layout);
    pass.run();
    EXPECT_TRUE(std::filesystem::exists(journal)) << "registered finishUps removed a live journal";
    expect_ups(ups, {"demo.json"});

    auto second = ws::write_up_journal(layout, "demo", 100);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().errno_value, EWOULDBLOCK);
    const std::string refusal = "project demo: another up is running (journal " + journal +
                                "): resource temporarily unavailable";
    EXPECT_EQ(second.error().text, refusal);

    ASSERT_EQ(::kill(child.pid, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(child.pid, &status, 0), child.pid);
    child.disarm();
    EXPECT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGKILL);
    ::close(from_child[0]);
    ::close(to_child[1]);

    // The killed up published nothing: no projects/demo.json. Go rolls the
    // five paths back and removes the journal.
    ws::RecoveryPass after(layout);
    after.run();
    EXPECT_FALSE(std::filesystem::exists(journal));
    for (const std::string &path : ws::up_rollback_paths(layout, "demo")) {
        EXPECT_FALSE(std::filesystem::exists(path)) << path;
    }
    expect_ups(ups, {});
    ws::finish_ups(layout, nullptr);
    expect_ups(ups, {});
}

TEST(UpJournal, RecordPresentIsNotRolledBack) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const std::string journal = ws::up_journal_path(layout, "demo");
    const std::string repo = layout.projects + "/demo.git";
    {
        auto hold = ws::write_up_journal(layout, "demo", 5);
        ASSERT_TRUE(hold.has_value()) << hold.error().to_string();
        // Drop the flock without end(): a killed up leaves the file.
    }
    touch(layout.projects + "/demo.json");
    touch(repo + "/HEAD");
    ws::finish_ups(layout, nullptr);
    EXPECT_TRUE(std::filesystem::exists(journal))
        << "an unloadable record is Go's error path: finish_existing_up leaves the journal";
    EXPECT_TRUE(std::filesystem::exists(repo + "/HEAD"))
        << "finish_ups rolled back a project that has a record";
    expect_ups(ws::up_dir(layout), {"demo.json"});
}

// A sink that keeps the call and forwards it to a real session, so a test
// checks both the arguments (message, keys, values) and the bytes.
struct ForwardingSink final : ws::AuditRecordSink {
    ws::AuditSession *session = nullptr;
    std::vector<std::pair<std::string, std::vector<ws::Attr>>> calls;
    void record(ws::Level level, std::string_view message, std::vector<ws::Attr> attrs) override {
        // The copy reaches the session: both sides see the same attributes.
        if (session != nullptr) {
            session->record(level, message, attrs);
        }
        calls.emplace_back(std::string(message), std::move(attrs));
    }
};

std::string attr_text(const ws::Attr &a) {
    switch (a.kind) {
        case ws::Attr::Kind::String:
            return a.text;
        case ws::Attr::Kind::Int:
            return std::to_string(a.i);
        case ws::Attr::Kind::Uint:
            return std::to_string(a.u);
        default:
            return "<not a text attribute>";
    }
}

TEST(UpJournal, RolledBackKilledUpIsAudited) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    const std::string journal = ws::up_journal_path(layout, "demo");
    make_rollback_tree(layout, "demo");
    {
        // A killed up: the flock is free, the journal file stays, no record.
        auto hold = ws::write_up_journal(layout, "demo", 5);
        ASSERT_TRUE(hold.has_value()) << hold.error().to_string();
    }

    ws::LogConfig cfg;
    cfg.log_file = dir("log") + "/audit.jsonl";
    cfg.state_dir = dir("state");
    auto session = ws::AuditSession::open(cfg, "corpus");
    ASSERT_TRUE(session) << session.error().to_string();
    {
        ForwardingSink sink;
        sink.session = session->get();
        ws::finish_ups(layout, &sink);

        ASSERT_EQ(sink.calls.size(), 1u);
        EXPECT_EQ(sink.calls[0].first, "killed up of a new project rolled back");
        const std::vector<ws::Attr> &attrs = sink.calls[0].second;
        ASSERT_EQ(attrs.size(), 1u) << "Go's auditLogger line has one attribute, project";
        EXPECT_EQ(attrs[0].key, "project");
        EXPECT_EQ(attr_text(attrs[0]), "demo");
        (*session)->flush();
    }

    // The rolled back up published nothing, so the record is the proof of the
    // rollback: the journal is gone and the paths are gone.
    EXPECT_FALSE(std::filesystem::exists(journal));
    for (const std::string &path : ws::up_rollback_paths(layout, "demo")) {
        EXPECT_FALSE(std::filesystem::exists(path)) << path;
    }

    // The audit session ends (destructor joins the thread) before the file is
    // read, so its close is the happens-before for the append.
    session->reset();
    const std::string logged = ws::test::read_file(cfg.log_file);
    EXPECT_NE(logged.find("killed up of a new project rolled back"), std::string::npos) << logged;
    EXPECT_NE(logged.find("\"project\":\"demo\""), std::string::npos) << logged;
}

// A cwd for the duration of one case, restored when it goes out of scope, so
// a failing assertion cannot leave the test binary in a TempDir that is then
// removed under it.
struct Cwd {
    std::string saved;
    Cwd() {
        char *const path = ::getcwd(nullptr, 0);
        if (path != nullptr) {
            saved = path;
            ::free(path);
        }
    }
    ~Cwd() {
        if (!saved.empty()) {
            (void)::chdir(saved.c_str());
        }
    }
    Cwd(const Cwd &) = delete;
    Cwd &operator=(const Cwd &) = delete;
};

// An empty Layout.projects makes the rollback refuse. Go's
// filepath.Join("", "demo.git") is "demo.git", a path relative to the cwd,
// and removeAll("demo.git") would delete a directory there that up never
// created. This tree's join_path("", "demo") yields "/demo", so
// up_rollback_paths returns "/demo.git", an absolute path at the host root.
// under_projects refuses the rollback in both readings and finish_ups stops
// the pass (journal.cpp:691-695), same as a RemoveAll error
// (journal.go:223-227). Nothing is deleted: not the five cwd-relative
// candidates, not a file
// outside the layout, not the journal.
TEST(UpJournal, EmptyProjectsRefusesRollbackAndDeletesNothing) {
    ws::test::TempDir dir;
    ws::Layout layout; // projects empty, as a Go Config field left empty
    layout.root = dir("root");
    layout.state = dir("state");
    std::filesystem::create_directories(layout.root);
    const std::string cwd = dir("cwd");
    std::filesystem::create_directories(cwd);
    const std::string outside = dir("outside");
    std::filesystem::create_directories(outside);
    touch(outside + "/sentinel");

    // A killed up: the journal has a free flock and no record, so the pass
    // takes the rollback branch, not finishExistingUp.
    const std::string journal = ws::up_journal_path(layout, "demo");
    {
        auto hold = ws::write_up_journal(layout, "demo", 6);
        ASSERT_TRUE(hold.has_value()) << hold.error().to_string();
    }
    ASSERT_TRUE(std::filesystem::exists(journal));
    const std::vector<std::string> candidates = {"demo.git", "demo.git.new", "demo.modules",
                                                 "demo.live", "demo.claim"};
    Cwd restore;
    ASSERT_EQ(::chdir(cwd.c_str()), 0);
    for (const std::string &relative : candidates) {
        touch("./" + relative); // touch creates the parent; a bare name has an empty one
    }

    ws::finish_ups(layout, nullptr);

    for (const std::string &relative : candidates) {
        EXPECT_TRUE(std::filesystem::exists(relative)) << "refused path was deleted: " << relative;
    }
    EXPECT_TRUE(std::filesystem::exists(outside + "/sentinel"));
    for (const std::string &relative : candidates) {
        EXPECT_TRUE(std::filesystem::exists(cwd + "/" + relative)) << "cwd file gone: " << relative;
    }
    // The journal stays, so the next round (with a real projects) still owns
    // this up; nothing else in state was removed.
    EXPECT_TRUE(std::filesystem::exists(journal));
    expect_ups(ws::up_dir(layout), {"demo.json"});
}

// Go's folderRecord.Lowers is a nil slice for a journal that omitted it or
// held null, and encoding/json writes nil as null; an empty JSON array is a
// non-nil empty slice and writes [].
TEST(FolderJournal, RecordLowersNullIsGoNil) {
    auto missing = ws::parse_folder_record_json(R"({"id":"leased","project":"p","kind":"overlay"})", "missing");
    ASSERT_TRUE(missing) << (missing ? "" : missing.error().to_string());
    EXPECT_TRUE(missing->lowers_null);
    EXPECT_NE(ws::folder_record_compact_json(*missing).find("\"lowers\":null"), std::string::npos);
    auto held_null =
        ws::parse_folder_record_json(R"({"id":"leased","project":"p","kind":"overlay","lowers":null})", "null");
    ASSERT_TRUE(held_null) << (held_null ? "" : held_null.error().to_string());
    EXPECT_TRUE(held_null->lowers_null);
    EXPECT_NE(ws::folder_record_compact_json(*held_null).find("\"lowers\":null"), std::string::npos);
    auto empty = ws::parse_folder_record_json(R"({"id":"leased","project":"p","kind":"overlay","lowers":[]})", "empty");
    ASSERT_TRUE(empty) << (empty ? "" : empty.error().to_string());
    EXPECT_FALSE(empty->lowers_null);
    EXPECT_NE(ws::folder_record_compact_json(*empty).find("\"lowers\":[]"), std::string::npos);
}

} // namespace

static_assert(std::is_base_of_v<ws::AuditRecordSink, ws::AuditSession>, "the daemon passes its AuditSession to finish_ups");
