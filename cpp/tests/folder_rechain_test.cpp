// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of folder_rechain_go_test.go (report lists, the three safepath shapes)
// and the folder-rechain kill points (journalpoints.go). A child killed at
// each exported point is recovered by recover_rechain: rolled back before the
// plan exists, rolled forward from it.

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/folder_rechain.hpp"
#include "core/journal_points.hpp"
#include "core/json_go.hpp"
#include "support.hpp"
#include "sys/process.hpp"

#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
#endif
#ifndef WS_RECHAIN_CHILD
#error "WS_RECHAIN_CHILD"
#endif

namespace {
namespace fs = std::filesystem;

std::string git(const std::string &dir, const std::vector<std::string> &args) {
    std::vector<std::string> full = {"-C", dir};
    full.insert(full.end(), args.begin(), args.end());
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_AUTHOR_NAME", "agent"},
        {"GIT_AUTHOR_EMAIL", "agent@x"},
        {"GIT_COMMITTER_NAME", "agent"},
        {"GIT_COMMITTER_EMAIL", "agent@x"},
        {"GIT_AUTHOR_DATE", "2026-01-01T00:00:00Z"},
        {"GIT_COMMITTER_DATE", "2026-01-01T00:00:00Z"},
    };
    auto ran = ovl::sys::spawn_piped("git", full, env, "/");
    EXPECT_TRUE(ran) << "spawn git";
    if (!ran) {
        return {};
    }
    ran->stdin_write = ovl::sys::UniqueFd();
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(ran->stdout_read.as_raw_fd(), buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    std::string err;
    for (;;) {
        const ssize_t n = ::read(ran->stderr_read.as_raw_fd(), buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        err.append(buf, static_cast<std::size_t>(n));
    }
    auto waited = ovl::sys::wait(ran->pid);
    EXPECT_TRUE(waited);
    EXPECT_EQ(waited ? *waited : -1, 0) << err;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

void write_file(const fs::path &path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << data;
}

struct Shape {
    ws::FolderRecord record;
    std::string old_base;
    std::string base;
    std::string root;
};

Shape make_shape(const std::string &root, const std::string &shape) {
    const std::string canon = root + "/p/canon";
    const std::string hooks = root + "/hooks";
    const std::string repo = root + "/p/folders/f.git";
    const std::string outside = root + "/outside";
    fs::create_directories(canon);
    fs::create_directories(hooks);
    fs::create_directories(outside);
    fs::create_directories(repo + "/refs/heads");
    fs::create_directories(repo + "/objects/info");
    git(canon, {"init", "-q", "-b", "main"});
    if (shape == "opaque") {
        write_file(canon + "/.gitignore", "gen\n");
        write_file(canon + "/d/keep.c", "keep\n");
        write_file(canon + "/d/old.c", "old\n");
        write_file(canon + "/top.c", "t\n");
    } else {
        write_file(canon + "/.gitignore", "gen\n");
        write_file(canon + "/top.c", "t\n");
    }
    git(canon, {"add", "-A"});
    git(canon, {"commit", "-qm", "O"});
    const std::string old_base = git(canon, {"rev-parse", "HEAD"});
    if (shape == "opaque") {
        write_file(canon + "/top.c", "t2\n");
        git(canon, {"add", "-A"});
    } else {
        const std::string name = shape == "rmtree" ? "precious" : "victim.txt";
        write_file(canon + "/gen/" + name, "UPSTREAM\n");
        git(canon, {"add", "-f", "gen/" + name});
    }
    git(canon, {"commit", "-qm", "N"});
    const std::string base = git(canon, {"rev-parse", "HEAD"});
    for (const auto &pair : {std::pair<std::string, std::string>{root + "/l0", old_base}, {root + "/l1", base}}) {
        fs::create_directories(pair.first);
        const std::string cmd = "git -C " + canon + " archive --format=tar " + pair.second + " | tar -x -C " + pair.first;
        EXPECT_EQ(std::system(cmd.c_str()), 0) << cmd;
    }
    write_file(repo + "/HEAD", old_base + "\n");
    write_file(repo + "/objects/info/alternates", canon + "/.git/objects\n");
    write_file(repo + "/config", "[core]\n\trepositoryformatversion = 0\n\tbare = false\n");
    const std::string read_tree = "GIT_DIR=" + repo + " GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null git read-tree " + old_base;
    EXPECT_EQ(std::system(read_tree.c_str()), 0);
    const std::string upper = root + "/upper";
    fs::create_directories(root + "/work");
    fs::create_directories(upper);
    fs::create_directories(root + "/trash");
    write_file(upper + "/.git", "gitdir: " + repo + "\n");
    if (shape == "escape" || shape == "rmtree") {
        if (::symlink(outside.c_str(), (upper + "/gen").c_str()) != 0) {
            ADD_FAILURE() << "symlink gen: " << std::strerror(errno);
        }
        if (shape == "rmtree") {
            write_file(outside + "/precious/state.json", "ENGINE\n");
        } else {
            write_file(outside + "/victim.txt", "ENGINE\n");
        }
    } else {
        write_file(upper + "/d/keep.c", "keep\n");
        write_file(upper + "/d/new.c", "new\n");
        write_file(upper + "/d/.wh..wh..opq", "");
    }
    Shape out;
    out.root = root;
    out.old_base = old_base;
    out.base = base;
    out.record.id = "f";
    out.record.project = "p";
    out.record.kind = "git";
    out.record.store = root;
    out.record.lowers = {root + "/l0"};
    out.record.view = "folder-f-0";
    out.record.mount = root + "/mnt";
    ws::FolderGit git_part;
    git_part.base = old_base;
    git_part.repo = repo;
    git_part.canonical = canon + "/.git";
    git_part.empty_hooks = hooks;
    out.record.git = git_part;
    return out;
}

std::string read_text(const std::string &path) {
    std::ifstream in(path);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

void write_world(const Shape &shape, const std::string &state, const std::string &views) {
    std::ofstream out(shape.root + "/world.txt");
    out << "state=" << state << "\n";
    out << "fuse=" << WS_FUSE_BIN << "\n";
    out << "views=" << views << "\n";
    out << "objects=" << shape.record.git->canonical << "/objects\n";
    out << "store=" << shape.record.store << "\n";
    out << "id=" << shape.record.id << "\n";
    out << "base=" << shape.base << "\n";
    out << "generation=" << shape.base << "\n";
    out << "new_lowers=" << shape.root << "/l1:" << shape.root << "/l0\n";
    out << "mountpoint=\n";
}

ws::RechainWorld world_of(const Shape &shape, const std::string &state, const std::string &views) {
    ws::RechainWorld world;
    world.layout.state = state;
    world.fuse_bin = WS_FUSE_BIN;
    world.views_root = views;
    world.object_store = shape.record.git->canonical + "/objects";
    return world;
}

TEST(FolderRechain, ReportEmptyListsAreLists) {
    const std::string text = ws::rechain_report({}, {}, {}, {}, {}, {}, 0).json();
    auto parsed = ws::json::parse(text);
    ASSERT_TRUE(parsed) << parsed.error();
    for (const char *key : {"written", "deleted", "skipped_gitlinks", "deleted_build_outputs", "dropped_same_as_new_lower", "touched"}) {
        const ws::json::Value *field = parsed->field(key);
        ASSERT_NE(field, nullptr) << key;
        EXPECT_EQ(field->dump(), "[]") << key;
    }
    EXPECT_EQ(parsed->field("deleted_build_bytes")->dump(), "0");
}

TEST(FolderRechain, ReportNonEmptyListsSurvive) {
    const auto report = ws::rechain_report({"src/f.c"}, {"src/a.c"}, {"sub"}, {"obj/f.o", "prog"}, {"include/lib.h"},
                                           {"src/main.c"}, 27646);
    auto parsed = ws::json::parse(report.json());
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->field("written")->dump(), "[\"src/f.c\"]");
    EXPECT_EQ(parsed->field("deleted")->dump(), "[\"src/a.c\"]");
    EXPECT_EQ(parsed->field("skipped_gitlinks")->dump(), "[\"sub\"]");
    EXPECT_EQ(parsed->field("deleted_build_outputs")->dump(), "[\"obj/f.o\",\"prog\"]");
    EXPECT_EQ(parsed->field("dropped_same_as_new_lower")->dump(), "[\"include/lib.h\"]");
    EXPECT_EQ(parsed->field("touched")->dump(), "[\"src/main.c\"]");
    EXPECT_EQ(parsed->field("deleted_build_bytes")->dump(), "27646");
}

TEST(FolderRechain, GlobCaseMatchesFnmatchcase) {
    EXPECT_TRUE(ws::glob_case("*", "build/keep.local"));
    EXPECT_TRUE(ws::glob_case("*.local", "build/keep.local"));
    EXPECT_TRUE(ws::glob_case("build/*", "build/keep.local"));
    EXPECT_FALSE(ws::glob_case("*.local", "build/keep.o"));
    EXPECT_TRUE(ws::glob_case("?bc", "abc"));
    EXPECT_FALSE(ws::glob_case("?bc", "bc"));
    EXPECT_TRUE(ws::glob_case("[!a]bc", "bbc"));
    EXPECT_FALSE(ws::glob_case("[!a]bc", "abc"));
    EXPECT_TRUE(ws::glob_case("[a-c]x", "bx"));
    EXPECT_FALSE(ws::glob_case("[a-c]x", "dx"));
    EXPECT_TRUE(ws::glob_case("[^a]bc", "abc"));
    EXPECT_FALSE(ws::glob_case("[^a]bc", "bbc"));
    EXPECT_TRUE(ws::glob_case("[^a]bc", "^bc"));
    EXPECT_TRUE(ws::glob_case("[a^]bc", "^bc"));
    EXPECT_FALSE(ws::glob_case("[a^]bc", "bbc"));
    EXPECT_TRUE(ws::glob_case("a[b", "a[b"));
    EXPECT_FALSE(ws::glob_case("a[b", "ab"));
    const auto kept = ws::build_outputs({"build/keep.local", "build/out.o", "build/sub/deep.local"}, {"build"}, {"*.local"});
    EXPECT_EQ(kept, std::vector<std::string>{"build/out.o"});
}

TEST(FolderRechain, SafepathShapes) {
    for (const char *shape : {"escape", "rmtree", "opaque"}) {
        SCOPED_TRACE(shape);
        ws::test::TempDir dir;
        const Shape fixture = make_shape(dir.path(), shape);
        auto ran = ws::run_rechain(fixture.record, WS_FUSE_BIN, "rechain", fixture.record.git->canonical + "/objects",
                                   fixture.record.lowers, {fixture.root + "/l1", fixture.root + "/l0"}, fixture.base);
        (void)ws::unmount_quiet(fixture.root + "/scratch/view");
        (void)ws::unmount_quiet(fixture.root + "/scratch/mnt");
        if (std::string(shape) != "opaque") {
            ASSERT_FALSE(ran) << ran->json;
            EXPECT_NE(ran.error().text.find(fixture.root + "/upper/gen"), std::string::npos) << ran.error().to_string();
            EXPECT_FALSE(fs::exists(fixture.root + "/rechain-plan/plan.json"));
            if (std::string(shape) == "escape") {
                EXPECT_EQ(read_text(fixture.root + "/outside/victim.txt"), "ENGINE\n");
            } else {
                EXPECT_EQ(read_text(fixture.root + "/outside/precious/state.json"), "ENGINE\n");
            }
            continue;
        }
        ASSERT_TRUE(ran) << ran.error().to_string();
        auto parsed = ws::json::parse(ran->json);
        ASSERT_TRUE(parsed) << ran->json;
        if (parsed->field("dropped_same_as_new_lower")) {
            for (const auto &item : parsed->field("dropped_same_as_new_lower")->array()) {
                EXPECT_NE(item.str(), "d/keep.c");
            }
        }
        fs::create_directories(fixture.root + "/mnt");
        fs::create_directories(fixture.root + "/trash");
        ws::FolderMountRequest request;
        request.id = "f";
        request.store = fixture.root;
        request.lowers = {fixture.root + "/l1", fixture.root + "/l0"};
        request.mountpoint = fixture.root + "/mnt";
        request.owner_uid = static_cast<int>(::getuid());
        request.owner_gid = static_cast<int>(::getgid());
        request.trash_max_bytes = 1 << 20;
        request.max_upper_bytes = 1 << 20;
        auto mounted = ws::start_folder_mount(WS_FUSE_BIN, request);
        ASSERT_TRUE(mounted) << mounted.error().to_string();
        std::vector<std::string> names;
        for (const auto &entry : fs::directory_iterator(fixture.root + "/mnt/d")) {
            names.push_back(entry.path().filename().string());
        }
        std::sort(names.begin(), names.end());
        EXPECT_EQ(names, (std::vector<std::string>{"keep.c", "new.c"}));
        auto stopped = ws::stop_folder_mount(*mounted);
        EXPECT_TRUE(stopped) << (stopped ? "" : stopped.error().to_string());
    }
}

TEST(FolderRechain, MaterializeWritesTheNewBase) {
    ws::test::TempDir dir;
    const Shape fixture = make_shape(dir.path(), "opaque");
    auto ran = ws::run_rechain(fixture.record, WS_FUSE_BIN, "materialize", fixture.record.git->canonical + "/objects",
                               fixture.record.lowers, fixture.record.lowers, fixture.base);
    (void)ws::unmount_quiet(fixture.root + "/scratch/view");
    (void)ws::unmount_quiet(fixture.root + "/scratch/mnt");
    ASSERT_TRUE(ran) << ran.error().to_string();
    EXPECT_EQ(read_text(fixture.root + "/upper/top.c"), "t2\n");
}

// R13: the rechain's git and unshare children start in sessions of their own
// (Go's sessionCommand in folder_rechain_go.go:71, 679, 894), or a kill(0) by
// either would reach the service. The test drives the real call,
// rechain_git_capture, with scripts in place of the programs: each reports
// its own pid and session (/proc/<pid>/stat field 6, read while it runs) and
// then hands over to the counting program, so the command itself still runs
// and its argv is unaltered.
// -- the shim, and the reading of what it reported --
// The shim scripts the test below puts in its PATH.
struct Shim {
    std::string bin_dir;
    std::string log;
};

std::vector<std::pair<std::string, std::string>> base_env() {
    std::vector<std::pair<std::string, std::string>> env;
    for (const char *name : {"PATH", "HOME", "TMPDIR", "USER", "LOGNAME"}) {
        if (const char *value = ::getenv(name); value != nullptr) {
            env.emplace_back(name, value);
        }
    }
    return env;
}

Shim make_shim(const std::string &root) {
    Shim shim;
    shim.bin_dir = root + "/bin";
    shim.log = root + "/sessions.log";
    fs::create_directories(shim.bin_dir);
    const std::string counter = ws::test::write_script(shim.bin_dir, "counting", ws::test::counting_script());
    // The record's name comes from WS_R13_NAME: $0 is the script path, which
    // says nothing about which program of the chain is reporting.
    const std::string report =
        "printf '%s pid=%s sid=%s cwd=%s\\n' \"$WS_R13_NAME\" \"$$\" \"$(cut -d' ' -f6 /proc/$$/stat)\" "
        "\"$(pwd)\" >> \"$WS_R13_LOG\"\n";
    (void)ws::test::write_script(shim.bin_dir, "git", "WS_R13_NAME=git\n" + report + "exec \"" + counter +
                                                          "\" \"$@\"\n");
    (void)ws::test::write_script(shim.bin_dir, "unshare", "WS_R13_NAME=unshare\n" + report + "exec \"" + counter +
                                                               "\" \"$@\"\n");
    (void)ws::test::write_script(shim.bin_dir, "sh", "WS_R13_NAME=sh\n" + report + "shift\nexec \"" + counter +
                                                          "\" \"$@\"\n");
    return shim;
}

struct Session {
    long pid = -1;
    long sid = -1;
    std::string cwd;
};

// The last shim run per program name in LOG, plus every raw line in RAW.
std::map<std::string, Session> sessions_of(const std::string &log, std::vector<std::string> *raw) {
    std::map<std::string, Session> seen;
    std::istringstream lines(ws::test::read_file(log));
    std::string line;
    while (std::getline(lines, line)) {
        if (raw != nullptr) {
            raw->push_back(line);
        }
        const std::size_t pid_at = line.find(" pid=");
        const std::size_t sid_at = line.find(" sid=");
        const std::size_t cwd_at = line.find(" cwd=");
        if (pid_at == std::string::npos || sid_at == std::string::npos || cwd_at == std::string::npos) {
            continue;
        }
        Session one;
        one.pid = std::stol(line.substr(pid_at + 5, sid_at - pid_at - 5));
        one.sid = std::stol(line.substr(sid_at + 5, cwd_at - sid_at - 5));
        one.cwd = line.substr(cwd_at + 5);
        seen[line.substr(0, pid_at)] = one;
    }
    return seen;
}

TEST(FolderRechain, GitAndUnshareChildrenLeadTheirOwnSession) {
    ws::test::TempDir dir;
    ::chmod(dir.path().c_str(), 0755);
    const Shim shim = make_shim(dir.path());
    std::vector<std::pair<std::string, std::string>> env = base_env();
    env.emplace_back("WS_R13_LOG", shim.log);
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    std::vector<std::string> raw;

    // The plain path (folder_rechain_go.go:71, :679, :894 through the Runner's
    // git with no work directory): git runs with r.Git.EmptyHooks.
    {
        const std::string hooks = dir.path() + "/hooks";
        fs::create_directories(hooks);
        const std::vector<std::string> args = {"-c", "core.hooksPath=" + hooks, "-c", "core.fsmonitor=false",
                                               "count-objects"};
        const auto ran = ws::rechain_git_capture(shim.bin_dir + "/git", args, env, "aaa\nbbb\nwant=2\n", "/");
        ASSERT_TRUE(ran) << ran.error().to_string();
        ASSERT_EQ(ran->code, 0) << "err[" << ran->err << "] log[" << ws::test::read_file(shim.log) << "]";
    }
    // The unshare path (the Runner's git on a work directory): unshare runs
    // the wrapped /bin/sh -c, whose command names the shim by PATH, as it
    // names git. /bin/sh itself stays the kernel's.
    {
        const std::vector<std::string> wrapped = {
            "--map-root-user", "--mount", "--", "/bin/sh", "-c",
            "mount --bind -o ro,nosymfollow \"$0\" \"$0\" && exec \"$@\"", "/some/work", "sh", "-c",
            "exec \"$@\"", "sh", "-c", "exec \"$@\"", shim.bin_dir + "/counting", "count-objects"};
        const auto ran = ws::rechain_git_capture(shim.bin_dir + "/unshare", wrapped, env, "aaa\nbbb\nwant=2\n", "/");
        ASSERT_TRUE(ran) << ran.error().to_string();
        std::cerr << "DBG code=" << ran->code << " err[" << ran->err << "] out[" << ran->out << "] log[" << ws::test::read_file(shim.log) << "]\n";
        ASSERT_EQ(ran->code, 0) << "err[" << ran->err << "] out[" << ran->out << "] log["
                                << ws::test::read_file(shim.log) << "]";
    }
    // unshare exec'd into the command, so the sh reported last: every link of
    // the chain is a session leader, which nothing inheriting this process's
    // session can be.
    const std::map<std::string, Session> seen = sessions_of(shim.log, &raw);
    for (const char *name : {"git", "unshare", "sh"}) {
        auto found = seen.find(name);
        ASSERT_NE(found, seen.end()) << "no " << name << " ran: " << ws::test::read_file(shim.log);
        EXPECT_GT(found->second.pid, 0) << name;
        EXPECT_GT(found->second.sid, 0) << name;
        EXPECT_NE(found->second.sid, self) << name << " shares this process's session " << self;
        EXPECT_EQ(found->second.sid, found->second.pid) << name << " does not lead its session";
        EXPECT_EQ(found->second.cwd, "/") << name << " ran outside /";
    }
}

std::vector<std::string> rechain_points() {
    std::vector<std::string> out;
    std::istringstream lines(ws::format_journal_points());
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("folder-rechain\t", 0) == 0) {
            const auto tab = line.find('\t', std::string("folder-rechain").size());
            const auto next = line.find('\t', tab + 1);
            out.push_back(line.substr(tab + 1, next - tab - 1));
        }
    }
    return out;
}

int exec_child(const std::string &mode, const std::string &root, const std::string &point) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!point.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point.c_str(), 1);
        }
        const char *argv[] = {WS_RECHAIN_CHILD, mode.c_str(), root.c_str(), nullptr};
        ::execv(WS_RECHAIN_CHILD, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return -WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}

TEST(FolderRechain, KillPointsConverge) {
    const auto points = rechain_points();
    ASSERT_EQ(points.size(), 9u);
#if !defined(WS_TESTHOOKS)
    GTEST_SKIP() << "the release hook does not die; the testhooks build kills the child";
#endif
    ws::test::TempDir clean_dir;
    const Shape clean = make_shape(clean_dir.path(), "opaque");
    const std::string clean_state = clean.root + "/state";
    fs::create_directories(clean_state + "/folders");
    ws::Layout clean_layout;
    clean_layout.state = clean_state;
    ASSERT_TRUE(ws::save_folder_record(clean_layout, clean.record));
    write_world(clean, clean_state, clean.root + "/views");
    fs::create_directories(clean.root + "/views");
    ASSERT_EQ(exec_child("run", clean.root, ""), 0) << "a clean rechain is the forward oracle";
    auto clean_record = ws::load_folder_record(clean_layout, "f");
    ASSERT_TRUE(clean_record);
    const std::string forward_top = read_text(clean.root + "/upper/top.c");
    const std::string forward_base = clean_record->git->base;
    const std::string forward_view = clean_record->view;

    const std::set<std::string> rolled_back = {"folder-journaled", "folder-view", "folder-stopped"};
    for (const std::string &point : points) {
        SCOPED_TRACE(point);
        ws::test::TempDir dir;
        const Shape fixture = make_shape(dir.path(), "opaque");
        const std::string state = fixture.root + "/state";
        fs::create_directories(state + "/folders");
        fs::create_directories(fixture.root + "/views");
        ws::Layout layout;
        layout.state = state;
        ASSERT_TRUE(ws::save_folder_record(layout, fixture.record));
        write_world(fixture, state, fixture.root + "/views");
        const std::string before = read_text(fixture.root + "/upper/top.c");
        const int status = exec_child("run", fixture.root, point);
        EXPECT_EQ(status, -SIGKILL) << point;
        (void)ws::unmount_quiet(fixture.root + "/scratch/view");
        (void)ws::unmount_quiet(fixture.root + "/scratch/mnt");
        if (point == "folder-journaled") {
            EXPECT_TRUE(fs::exists(state + "/folders/f.rechain")) << "the journal precedes the first destructive step";
            EXPECT_FALSE(fs::exists(fixture.root + "/rechain-plan/plan.json"));
            EXPECT_EQ(read_text(fixture.root + "/upper/top.c"), before);
        }
        auto world = world_of(fixture, state, fixture.root + "/views");
        auto recovered = ws::recover_rechain(world, "f");
        EXPECT_TRUE(recovered) << (recovered ? "" : recovered.error().to_string());
        (void)ws::unmount_quiet(fixture.root + "/scratch/view");
        (void)ws::unmount_quiet(fixture.root + "/scratch/mnt");
        EXPECT_FALSE(fs::exists(state + "/folders/f.rechain"));
        auto record = ws::load_folder_record(layout, "f");
        ASSERT_TRUE(record);
        if (rolled_back.count(point) != 0) {
            EXPECT_EQ(record->git->base, fixture.old_base);
            EXPECT_EQ(record->view, "folder-f-0");
            EXPECT_FALSE(fs::exists(fixture.root + "/views/folder-f-1"));
            EXPECT_EQ(read_text(fixture.root + "/upper/top.c"), before);
        } else {
            EXPECT_EQ(record->git->base, forward_base);
            EXPECT_EQ(record->view, forward_view);
            EXPECT_FALSE(fs::exists(fixture.root + "/rechain-plan/plan.json"));
            EXPECT_EQ(read_text(fixture.root + "/upper/top.c"), forward_top);
            EXPECT_TRUE(fs::exists(fixture.root + "/views/" + forward_view));
            EXPECT_FALSE(fs::exists(fixture.root + "/views/folder-f-0"));
        }
    }
}

} // namespace
