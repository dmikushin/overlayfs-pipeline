// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of folder_rechain_go_test.go (report lists, the three safepath shapes)
// and the git-capture session check. The folder-rechain kill points through
// the rechain command are in folder_ops_go_test.cpp (RechainBaseChecks,
// RechainRun), recorded from Go.

#include <sys/stat.h>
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
#include "core/json_go.hpp"
#include "support.hpp"
#include "sys/process.hpp"

#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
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

// Go recording: tests use a PATH git wrapper whose merge-tree exits 1 with a
// tree and no named paths. marker returns marked; none reaches Go's quoted
// stdout/stderr refusal; lsfail reaches its ls-tree exit-status error.
TEST(FolderRechain, MergeTreeUnnamedFallbackMatchesGoRecording) {
    ws::test::TempDir dir;
    const Shape fixture = make_shape(dir.path(), "opaque");
    const std::string bin = dir("bin");
    ASSERT_TRUE(fs::create_directory(bin));
    const std::string wrapper = bin + "/git";
    {
        std::ofstream out(wrapper);
        out << "#!/bin/sh\n"
            << "case \"$*\" in\n"
            << "*merge-tree*) printf '%s\\n' \"$FSREAD_TREE\"; printf 'unnamed conflict\\n' >&2; exit 1;;\n"
            << "*ls-tree*) case \"$FSREAD_CASE\" in lsfail) printf 'ls failed\\n' >&2; exit 7;; marker) printf '100644 blob blobmarker\\tmarked\\000';; *) printf '100644 blob blobplain\\tplain\\000';; esac;;\n"
            << "*cat-file*blobmarker*) printf '<<<<<<< ours\\n';;\n"
            << "*cat-file*) printf 'ordinary\\n';;\n"
            << "*) exec /usr/bin/git \"$@\";;\n"
            << "esac\n";
    }
    ASSERT_EQ(::chmod(wrapper.c_str(), 0755), 0);
    const char *prior = ::getenv("PATH");
    const std::string old_path = prior == nullptr ? "" : prior;
    ASSERT_EQ(::setenv("PATH", (bin + ":" + old_path).c_str(), 1), 0);
    std::ifstream golden(std::string(WS_REPO) + "/tests/rechain/merge_fallback.golden");
    ASSERT_TRUE(golden) << "Go recorder output is tracked";
    std::vector<std::string> expected;
    for (std::string line; std::getline(golden, line);) expected.push_back(line);
    ASSERT_EQ(expected.size(), 3u);
    const std::string tree = git(fixture.root + "/p/canon", {"rev-parse", fixture.base + "^{tree}"});
    ASSERT_EQ(::setenv("FSREAD_TREE", tree.c_str(), 1), 0);
    for (const auto &[which, golden_line] : std::vector<std::pair<std::string, std::string>>{
             {"none", expected[1]}, {"lsfail", expected[2]},
         }) {
        ASSERT_EQ(::setenv("FSREAD_CASE", which.c_str(), 1), 0);
        const auto ran = ws::run_rechain(fixture.record, WS_FUSE_BIN, "rechain", fixture.record.git->canonical + "/objects",
                                         fixture.record.lowers, fixture.record.lowers, fixture.base);
        EXPECT_FALSE(ran) << which;
        if (!ran) {
            std::string expected_error = golden_line.substr(4); // strip Go recorder's ERR prefix
            if (which == "none") {
                const std::string needle = "stdout=\"tree\\n\"";
                expected_error.replace(expected_error.find(needle), needle.size(), "stdout=\"" + tree + "\\n\"");
            } else {
                const std::string needle = "-z tree:";
                expected_error.replace(expected_error.find(needle), needle.size(), "-z " + tree + ":");
            }
            EXPECT_EQ(ran.error().text, expected_error) << which;
        }
    }
    ASSERT_EQ(::setenv("FSREAD_CASE", "marker", 1), 0);
    const auto marker = ws::run_rechain(fixture.record, WS_FUSE_BIN, "rechain", fixture.record.git->canonical + "/objects",
                                        fixture.record.lowers, fixture.record.lowers, fixture.base);
    (void)ws::unmount_quiet(fixture.root + "/scratch/view");
    (void)ws::unmount_quiet(fixture.root + "/scratch/mnt");
    ASSERT_TRUE(marker) << (marker ? "" : marker.error().to_string());
    EXPECT_EQ(expected[0], "tree|marked|<nil>");
    // The Go recorder's `marked` field is its exact conflict path. Check that
    // C++ path list rather than merely searching arbitrary JSON text.
    EXPECT_NE(marker->json.find("\"conflicts\":[\"marked\"]"), std::string::npos) << marker->json;
    ASSERT_EQ(::setenv("PATH", old_path.c_str(), 1), 0);
    ASSERT_EQ(::unsetenv("FSREAD_TREE"), 0);
    ASSERT_EQ(::unsetenv("FSREAD_CASE"), 0);
}

// R13: rechain_git_capture is the call git and /usr/bin/unshare both go through
// (folder_rechain_go.go sessionCommand at 71, 679 and 894). The program is a
// script so the session it records is the session that call started.
TEST(FolderRechain, GitCaptureChildLeadsItsOwnSession) {
    ws::test::TempDir dir;
    const std::string sid_path = dir("sid");
    const std::string program = dir("program");
    {
        std::ofstream out(program);
        out << "#!/usr/bin/python3\n"
            << "import os\n"
            << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n";
    }
    ASSERT_EQ(::chmod(program.c_str(), 0755), 0);
    const auto ran = ws::rechain_git_capture(program, {"count-objects"}, {}, {}, "/");
    ASSERT_TRUE(ran) << ran.error().to_string();
    ASSERT_EQ(ran->code, 0) << ran->err;
    std::ifstream in(sid_path);
    long sid = -1;
    in >> sid;
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    EXPECT_GT(sid, 0);
    EXPECT_NE(sid, self);
}

} // namespace
