// SPDX-License-Identifier: GPL-2.0-or-later
//
// Journal bytes against tests/formats (README normalization inverted: the
// golden body, with /corpus and <volatile:pid> substituted, is what the
// writer must emit). Recovery order is the list copied from journal.go:51-62,
// not from kRecoveryOrder, so the two cannot drift by sharing a constant.
// The atomic-temp sweep's predicate is Go's: age >= time.Minute and
// atomicTempName, regular files only, only in the directories journal.go
// lists.

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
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
    // finishPurges is a no-op in this slice: a purge journal survives the pass.
    ASSERT_TRUE(ws::write_purge_journal(layout, "demo", {"/kept"}).has_value());
    pass.run();
    EXPECT_TRUE(std::filesystem::exists(ws::purge_journal_path(layout, "demo")));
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

} // namespace
