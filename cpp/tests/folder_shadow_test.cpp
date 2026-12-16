// SPDX-License-Identifier: GPL-2.0-or-later
//
// Shadow differential goldens (tests/engine/testdata/shadow) and the Go cases
// TestShadowMatchesRecorded, TestShadowWaitsAsRecorded,
// TestShadowExcludesThePublishedLineNotTheBase,
// TestFolderShadowBoundaryIsThePublishedTip.

#include "core/folder_rechain.hpp"
#include "core/folder_gitstate.hpp"
#include "core/folder_shadow.hpp"
#include "core/journal.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <fstream>
#include <regex>
#include <sstream>
#include <tuple>

#ifndef WS_REPO
#error "WS_REPO"
#endif

#ifndef WS_FUSE_BIN
#error "WS_FUSE_BIN"
#endif
#ifndef WS_CPP_DIR
#error "WS_CPP_DIR"
#endif

namespace {

const char *kFuse = WS_FUSE_BIN;
const std::string kGold = std::string(WS_CPP_DIR) + "/../tests/engine/testdata/shadow";

void require_fuse() {
    struct stat st {};
    ASSERT_EQ(::lstat(kFuse, &st), 0) << kFuse;
    ASSERT_TRUE(S_ISREG(st.st_mode)) << kFuse;
    ASSERT_FALSE(S_ISLNK(st.st_mode));
}

std::string git_id(const std::string &dir, const std::vector<std::string> &args) {
    int in_pipe[2];
    int out_pipe[2];
    int err_pipe[2];
    EXPECT_EQ(::pipe(out_pipe), 0);
    EXPECT_EQ(::pipe(err_pipe), 0);
    EXPECT_EQ(::pipe(in_pipe), 0);
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        ::dup2(out_pipe[1], 1);
        ::dup2(err_pipe[1], 2);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        std::vector<std::string> argv = {"git", "-C", dir};
        argv.insert(argv.end(), args.begin(), args.end());
        std::vector<char *> av;
        for (auto &a : argv) {
            av.push_back(a.data());
        }
        av.push_back(nullptr);
        ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
        ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
        ::setenv("GIT_AUTHOR_NAME", "agent", 1);
        ::setenv("GIT_AUTHOR_EMAIL", "agent@x", 1);
        ::setenv("GIT_COMMITTER_NAME", "agent", 1);
        ::setenv("GIT_COMMITTER_EMAIL", "agent@x", 1);
        ::setenv("GIT_AUTHOR_DATE", "2026-01-01T00:00:00Z", 1);
        ::setenv("GIT_COMMITTER_DATE", "2026-01-01T00:00:00Z", 1);
        ::unsetenv("GIT_DIR");
        ::unsetenv("GIT_WORK_TREE");
        ::unsetenv("GIT_OBJECT_DIRECTORY");
        ::unsetenv("GIT_INDEX_FILE");
        ::unsetenv("GIT_ALTERNATE_OBJECT_DIRECTORIES");
        ::execvp(av[0], av.data());
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    std::string out, err;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(out_pipe[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    for (;;) {
        const ssize_t n = ::read(err_pipe[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        err.append(buf, static_cast<std::size_t>(n));
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << err << " git " << dir;
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

void write_file(const std::string &path, const std::string &data, mode_t mode) {
    const auto slash = path.rfind('/');
    if (slash != std::string::npos) {
        std::filesystem::create_directories(path.substr(0, slash));
    }
    {
        std::ofstream out(path, std::ios::binary);
        ASSERT_TRUE(out) << path;
        out << data;
    }
    ASSERT_EQ(::chmod(path.c_str(), mode), 0) << path;
}

struct UmaskGuard {
    mode_t old;
    explicit UmaskGuard(mode_t mask) : old(::umask(mask)) {}
    ~UmaskGuard() { ::umask(old); }
};

struct Fixture {
    std::string root;
    ws::FolderRecord folder;
    std::string published;
    std::string base;
};

void shadow_fixture(const std::string &root, Fixture &f) {
    UmaskGuard umask_guard(0022);
    f.root = root;
    const std::string store = root + "/p/folders/f";
    const std::string repo = root + "/p/folders/f.git";
    const std::string canon = root + "/p/canon.git";
    const std::string hooks = root + "/hooks";
    const std::string work = root + "/work";
    std::filesystem::create_directories(store);
    std::filesystem::create_directories(std::filesystem::path(repo).parent_path());
    std::filesystem::create_directories(hooks);
    std::filesystem::create_directories(work);
    git_id(work, {"init", "-q", "-b", "main"});
    write_file(work + "/.gitignore", "*.o\n*.local\ncache/\n", 0644);
    write_file(work + "/src/f.c", "int f(void) { return 1; }\n", 0644);
    write_file(work + "/base.txt", "base\n", 0644);
    write_file(work + "/tool.sh", "#!/bin/sh\necho tool\n", 0755);
    write_file(work + "/secret.txt", "s\n", 0644);
    write_file(work + "/sub/.gitignore", "*.o\n", 0644);
    write_file(work + "/sub/keep.c", "int k(void) { return 0; }\n", 0644);
    git_id(work, {"add", "-A"});
    const std::string sub = root + "/sub-src";
    std::filesystem::create_directories(sub);
    git_id(sub, {"init", "-q", "-b", "main"});
    write_file(sub + "/keep.c", "int k(void) { return 0; }\n", 0644);
    git_id(sub, {"add", "-A"});
    git_id(sub, {"commit", "-qm", "sub"});
    const std::string sub_head = git_id(sub, {"rev-parse", "HEAD"});
    git_id(work, {"update-index", "--add", "--replace", "--cacheinfo", "160000," + sub_head + ",sub"});
    git_id(work, {"commit", "-qm", "base"});
    f.base = git_id(work, {"rev-parse", "HEAD"});
    write_file(work + "/advanced.txt", "advanced on the published line\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-q", "-m", "published advances"});
    git_id(work, {"checkout", "-q", f.base, "--", "."});
    f.published = git_id(work, {"rev-parse", "HEAD"});
    write_file(work + "/src/f.c", "int f(void) { return 2; }\n", 0644);
    write_file(work + "/notes.txt", "agent notes\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-qm", "agent"});
    const std::string agent = git_id(work, {"rev-parse", "HEAD"});
    git_id(work, {"branch", "topic"});
    git_id(work, {"tag", "t1"});
    write_file(work + "/topic.txt", "topic\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-qm", "topic"});
    git_id(work, {"checkout", "-q", "main"});
    git_id(work, {"reset", "-q", "--soft", agent});
    write_file(work + "/staged.txt", "staged\n", 0644);
    git_id(work, {"add", "staged.txt"});
    std::filesystem::create_directories(canon);
    git_id(canon, {"init", "-q", "--bare"});
    git_id(work, {"push", "-q", canon, f.published + ":refs/heads/published"});
    std::filesystem::copy(work + "/.git", repo, std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks);
    const std::string shadow = root + "/p/shadows/f.git";
    std::filesystem::create_directories(shadow);
    git_id(shadow, {"init", "-q", "--bare"});
    write_file(shadow + "/objects/info/alternates", canon + "/objects\n", 0600);
    for (const auto &ent : std::filesystem::directory_iterator(repo + "/objects")) {
        const auto dest = std::filesystem::path(shadow + "/objects") / ent.path().filename();
        std::filesystem::copy(ent.path(), dest,
                             std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing |
                                 std::filesystem::copy_options::copy_symlinks);
    }
    const std::string sub_mod = repo + "/modules/sub";
    std::filesystem::remove_all(sub_mod);
    std::filesystem::create_directories(sub_mod);
    git_id(sub_mod, {"init", "-q", "--bare"});
    std::filesystem::remove_all(sub_mod + "/objects");
    std::filesystem::copy(sub + "/.git/objects", sub_mod + "/objects",
                         std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks);
    git_id(sub_mod, {"update-ref", "refs/heads/main", sub_head});
    const std::string l1 = root + "/l1";
    const std::string l0 = root + "/l0";
    std::filesystem::create_directories(l1);
    std::filesystem::create_directories(l0);
    const std::string tar = git_id(repo, {"archive", "--format=tar", "HEAD"});
    // git_id trims and captures text; archive is binary. Use a direct pipe below.
    (void)tar;
    {
        int pipefd[2];
        ASSERT_EQ(::pipe(pipefd), 0);
        const pid_t arch = ::fork();
        ASSERT_GE(arch, 0);
        if (arch == 0) {
            ::dup2(pipefd[1], 1);
            ::close(pipefd[0]);
            ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
            ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
            ::execlp("git", "git", "-C", repo.c_str(), "archive", "--format=tar", "HEAD", nullptr);
            _exit(127);
        }
        ::close(pipefd[1]);
        const pid_t untar = ::fork();
        ASSERT_GE(untar, 0);
        if (untar == 0) {
            ::dup2(pipefd[0], 0);
            ::execlp("tar", "tar", "-x", "-C", l1.c_str(), nullptr);
            _exit(127);
        }
        ::close(pipefd[0]);
        int st = 0;
        ::waitpid(arch, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        ::waitpid(untar, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    ASSERT_EQ(::chmod((l1 + "/tool.sh").c_str(), 0755), 0);
    write_file(l1 + "/sub/.gitignore", "*.o\n", 0644);
    write_file(l1 + "/sub/keep.c", "int k(void) { return 0; }\n", 0644);
    write_file(l1 + "/gone.txt", "gone\n", 0644);
    write_file(store + "/upper/.wh.gone.txt", "", 0600);
    write_file(store + "/upper/src/f.c", "int f(void) { return 3; }\n", 0644);
    write_file(store + "/upper/staged.txt", "staged\n", 0644);
    write_file(store + "/upper/untracked.txt", "untracked\n", 0644);
    write_file(store + "/upper/build/out.o", "obj\n", 0644);
    write_file(store + "/upper/build/keep.local", "work in a build dir\n", 0644);
    write_file(store + "/upper/notes.local", "work\n", 0644);
    write_file(store + "/upper/sub/x.o", "submodule object\n", 0644);
    write_file(store + "/upper/secret.txt", "s\n", 0640);
    f.folder.id = "f";
    f.folder.project = "p";
    f.folder.store = store;
    f.folder.lowers = {l0, l1};
    f.folder.build_dirs = {"build"};
    f.folder.ignored_work = {"*.local"};
    f.folder.max_upper_bytes = 64 << 20;
    ws::FolderGit git;
    git.repo = repo;
    git.canonical = canon;
    git.empty_hooks = hooks;
    git.base = f.base;
    f.folder.git = git;
}

std::string git_stdin(const std::string &git_dir, const std::string &input, const std::vector<std::string> &args);

ws::ShadowRun make_run(const Fixture &f) {
    ws::ShadowRun run;
    run.folder = f.folder;
    run.fuse_bin = kFuse;
    run.store = f.folder.git->canonical + "/objects";
    run.base = f.folder.git->base;
    run.published = f.published;
    return run;
}

const ws::json::Value *field(const ws::json::Value &obj, const char *key) {
    const ws::json::Value *v = obj.field(key);
    EXPECT_NE(v, nullptr) << key;
    return v;
}

TEST(FolderShadow, MatchesRecordedGolden) {
    require_fuse();
    ws::test::TempDir dir;
    Fixture f;
    shadow_fixture(dir.path(), f);
    auto rep = ws::run_shadow(make_run(f));
    ASSERT_TRUE(rep) << rep.error().to_string();
    if (!rep->waiting.empty()) {
        FAIL() << rep->waiting;
    }
    const std::string golden_text = ws::test::read_file(kGold + "/take.json");
    auto want = ws::json::parse(golden_text);
    ASSERT_TRUE(want) << want.error();
    EXPECT_EQ(rep->mode, "shadow");
    EXPECT_EQ(rep->clean, field(*want, "clean")->boolean());
    EXPECT_EQ(rep->head, field(*want, "head")->str());
    EXPECT_EQ(rep->head_tree, field(*want, "head_tree")->str());
    EXPECT_EQ(rep->index_tree, field(*want, "index_tree")->str());
    EXPECT_EQ(rep->w_tree, field(*want, "w_tree")->str());
    EXPECT_EQ(rep->ignored_build, field(*want, "ignored_build")->integer());
    EXPECT_EQ(rep->unchanged, false);
    std::vector<std::string> work;
    for (const auto &v : field(*want, "ignored_work")->array()) {
        work.push_back(v.str());
    }
    EXPECT_EQ(rep->ignored_work, work);
    std::vector<std::string> unstored;
    for (const auto &v : field(*want, "ignored_work_not_stored")->array()) {
        unstored.push_back(v.str());
    }
    EXPECT_EQ(rep->ignored_work_not_stored, unstored);
    const ws::json::Value *modes = field(*want, "modes");
    ASSERT_NE(modes, nullptr);
    EXPECT_EQ(rep->modes.size(), 1u);
    if (!rep->modes.empty()) {
        EXPECT_EQ(rep->modes[0].first, "secret.txt");
        EXPECT_EQ(rep->modes[0].second, modes->field("secret.txt")->str());
    }
    auto state = ws::read_shadow_commit(f.folder);
    ASSERT_TRUE(state) << state.error().to_string();
    const std::string state_text = ws::test::read_file(kGold + "/state.json");
    auto state_want = ws::json::parse(state_text);
    ASSERT_TRUE(state_want);
    EXPECT_EQ(state->tree, state_want->field("tree")->str());
    auto rec = ws::json::parse(state->record_json);
    ASSERT_TRUE(rec) << state->record_json;
    // TestShadowMatchesRecorded: the whole record, taken deleted. Key order
    // does not matter; Go remarshals both sides.
    const auto same_value = [](const auto &self, const ws::json::Value &a, const ws::json::Value &b) -> bool {
        if (a.kind() != b.kind()) {
            return false;
        }
        switch (a.kind()) {
        case ws::json::Value::Kind::Null:
            return true;
        case ws::json::Value::Kind::Bool:
            return a.boolean() == b.boolean();
        case ws::json::Value::Kind::Int:
            return a.integer() == b.integer();
        case ws::json::Value::Kind::String:
            return a.str() == b.str();
        case ws::json::Value::Kind::Array:
            if (a.array().size() != b.array().size()) {
                return false;
            }
            for (std::size_t i = 0; i < a.array().size(); ++i) {
                if (!self(self, a.array()[i], b.array()[i])) {
                    return false;
                }
            }
            return true;
        case ws::json::Value::Kind::Object: {
            std::map<std::string, const ws::json::Value *> left;
            std::map<std::string, const ws::json::Value *> right;
            for (const auto &pair : a.object()) {
                if (pair.first == "taken") {
                    continue;
                }
                left.emplace(pair.first, &pair.second);
            }
            for (const auto &pair : b.object()) {
                if (pair.first == "taken") {
                    continue;
                }
                right.emplace(pair.first, &pair.second);
            }
            if (left.size() != right.size()) {
                return false;
            }
            for (const auto &pair : left) {
                const auto found = right.find(pair.first);
                if (found == right.end() || !self(self, *pair.second, *found->second)) {
                    return false;
                }
            }
            return true;
        }
        }
        return false;
    };
    EXPECT_TRUE(same_value(same_value, *rec, *state_want->field("record")))
        << state->record_json << " vs " << state_want->field("record")->dump();
    // Parents' trees, sorted, against the golden.
    const std::string parents = git_id(f.root + "/p/shadows/f.git", {"rev-list", "--parents", "-n", "1", state->commit});
    std::istringstream ps(parents);
    std::vector<std::string> trees;
    std::string tok;
    ps >> tok;
    while (ps >> tok) {
        trees.push_back(git_id(f.root + "/p/shadows/f.git", {"rev-parse", tok + "^{tree}"}));
    }
    std::sort(trees.begin(), trees.end());
    std::vector<std::string> want_trees;
    for (const auto &v : state_want->field("parent_trees")->array()) {
        want_trees.push_back(v.str());
    }
    EXPECT_EQ(trees, want_trees);
    // Pack boundary is the published tip, not the folder base.
    bool saw_pack = false;
    for (const auto &call : ws::last_shadow_git_calls()) {
        for (const std::string &a : call.argv) {
            if (a == "pack-objects") {
                saw_pack = true;
                EXPECT_NE(call.stdin_bytes.find("^" + f.published), std::string::npos) << call.stdin_bytes;
                EXPECT_EQ(call.stdin_bytes.find("^" + f.base), std::string::npos) << call.stdin_bytes;
            }
        }
    }
    EXPECT_TRUE(saw_pack);
    bool saw_unshare = false;
    for (const auto &call : ws::last_shadow_git_calls()) {
        if (!call.argv.empty() && call.argv[0] == "/usr/bin/unshare") {
            saw_unshare = true;
            ASSERT_GE(call.argv.size(), 8u);
            EXPECT_EQ(call.argv[1], "--map-root-user");
            EXPECT_EQ(call.argv[2], "--mount");
            EXPECT_EQ(call.argv[5], "-c");
            EXPECT_NE(call.argv[6].find("mount --bind -o ro,nosymfollow"), std::string::npos);
            break;
        }
    }
    EXPECT_TRUE(saw_unshare);
    auto again = ws::run_shadow(make_run(f));
    ASSERT_TRUE(again) << again.error().to_string();
    EXPECT_TRUE(again->unchanged);
    EXPECT_EQ(again->commit, rep->commit);
}

// Go's upperFiles keeps a fifo (folder_rechain_go.go:346-357). W4G's
// upper_files must do the same; a private copy used to drop it.
TEST(FolderShadow, JobReportJsonMatchesGoMapOrderingAndOmitEmpty) {
    ws::ShadowJobReport report;
    report.shadow.mode = "shadow";
    report.shadow.head = "head";
    report.shadow.head_tree = "head-tree";
    report.shadow.index_tree = "index-tree";
    report.shadow.w_tree = "work-tree";
    report.shadow.clean = true;
    report.shadow.ignored_work = {"ignored"};
    report.shadow.ignored_work_not_stored = {"outside"};
    report.shadow.ignored_build = 3;
    report.shadow.modes = {{"b", "0644"}, {"a", "0755"}};
    report.shadow.unchanged = false;
    report.shadow.seconds = 1.5;
    report.git_work = {"stash"};
    report.gitstate = "gitstate";
    report.shadow_bytes = 42;
    report.shadow_cap = 64;
    EXPECT_EQ(ws::folder_shadow_job_json(report),
              "{\"clean\":true,\"git_work\":[\"stash\"],\"gitstate\":\"gitstate\",\"head\":\"head\",\"head_tree\":\"head-tree\",\"ignored_build\":3,\"ignored_work\":[\"ignored\"],\"ignored_work_not_stored\":[\"outside\"],\"index_tree\":\"index-tree\",\"mode\":\"shadow\",\"modes\":{\"a\":\"0755\",\"b\":\"0644\"},\"seconds\":1.5,\"shadow_bytes\":42,\"shadow_cap\":64,\"unchanged\":false,\"w_tree\":\"work-tree\"}\n");
    report.waiting = "objects missing";
    EXPECT_EQ(ws::folder_shadow_job_json(report), "{\"waiting\":\"objects missing\"}\n");
}

TEST(FolderShadow, JobMatchesGoRecordedFixtures) {
    require_fuse();
    ws::test::TempDir dir;
    const std::string root = dir.path() + "/fixtures";
    const std::string fixture_root = root + "/fixture";
    const std::string go_root = root + "/go";
    const std::string cpp_root = root + "/cpp";
    const std::string script = std::string(WS_REPO) + "/tests/gitstate/build_fixtures.py";
    ASSERT_EQ(::system(("python3 " + script + " " + fixture_root).c_str()), 0);
    std::filesystem::copy(fixture_root, go_root, std::filesystem::copy_options::recursive);
    std::filesystem::copy(fixture_root, cpp_root, std::filesystem::copy_options::recursive);
    const std::vector<std::string> cases = {"clean", "dirty-index", "dirty-worktree", "untracked", "ignored", "stash", "notes", "submodule", "cap-exceeded", "hidden-index-edit", "own-work", "stash-work", "notes-work", "submodule-dirty"};
    const auto retarget_records = [&](const std::string &target) {
        for (const std::string &name : cases) {
            const std::string path = target + "/" + name + "/folderRecord.json";
            std::string bytes = ws::test::read_file(path);
            for (std::size_t at = 0; (at = bytes.find(fixture_root, at)) != std::string::npos; at += target.size()) {
                bytes.replace(at, fixture_root.size(), target);
            }
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            ASSERT_TRUE(out) << path;
            out << bytes;
        }
    };
    retarget_records(go_root);
    retarget_records(cpp_root);
    ASSERT_EQ(::setenv("GIT_AUTHOR_DATE", "2026-01-01T00:00:00Z", 1), 0);
    ASSERT_EQ(::setenv("GIT_COMMITTER_DATE", "2026-01-01T00:00:00Z", 1), 0);
    for (const std::string &name : cases) {
        SCOPED_TRACE(name);
        const std::string go_path = go_root + "/" + name;
        const std::string cpp_path = cpp_root + "/" + name;
        const std::string command = "cd " + std::string(WS_REPO) + " && GITSTATE_FIXTURE_ROOT=" + go_root +
                                    " FOLDER_TEST_FUSE=" + std::string(kFuse) + " GO111MODULE=on go test -overlay " +
                                    dir.path() + "/overlay.json ./internal/engine -run TestFolderShadowJobRecordDifferential/" + name + "$ -count=1";
        std::ofstream overlay(dir.path() + "/overlay.json");
        ASSERT_TRUE(overlay);
        overlay << "{\"Replace\":{\"" << std::string(WS_REPO)
                << "/internal/engine/folder_shadow_job_recorder_test.go\":\"" << std::string(WS_REPO)
                << "/tests/gitstate/recorder_test.go\"}}\n";
        overlay.close();
        ASSERT_EQ(::system(command.c_str()), 0);
        auto record = ws::test::read_file(cpp_path + "/folderRecord.json");
        auto folder = ws::parse_folder_record_json(record, cpp_path + "/folderRecord.json");
        ASSERT_TRUE(folder) << folder.error().to_string();
        ws::ShadowRun run;
        run.folder = *folder;
        run.fuse_bin = kFuse;
        run.store = folder->git->canonical + "/objects";
        run.base = folder->git->base;
        run.published = folder->pending->base;
        auto result = ws::folder_shadow_job(run);
        ASSERT_TRUE(result) << result.error().to_string();
        // folderShadowJob records its wall-clock taken timestamp; runShadowGo
        // records its duration.  Both are volatile, unlike every other byte.
        // `commit` hashes the record's volatile `taken`; the compressed pack
        // makes refused.bytes vary with that commit. No production hook can
        // make Go's time.Now deterministic.
        const std::string raw_want = ws::test::read_file(go_path + "/go-report.json");
        const std::string raw_got = ws::folder_shadow_job_json(*result);
        auto original_want = ws::json::parse(raw_want);
        auto original_got = ws::json::parse(raw_got);
        ASSERT_TRUE(original_want) << raw_want;
        ASSERT_TRUE(original_got) << raw_got;
        if (const auto *want_refused = original_want->field("refused")) {
            const auto *got_refused = original_got->field("refused");
            ASSERT_NE(got_refused, nullptr);
            EXPECT_GT(want_refused->field("bytes")->integer(), want_refused->field("cap")->integer());
            EXPECT_GT(got_refused->field("bytes")->integer(), got_refused->field("cap")->integer());
            EXPECT_LE(std::llabs(want_refused->field("bytes")->integer() - got_refused->field("bytes")->integer()), 8);
        }
        const std::regex volatile_fields("\\\"(commit|seconds|taken)\\\":[^,}]+", std::regex::ECMAScript);
        const std::regex refused_bytes("\\\"bytes\\\":[0-9]+", std::regex::ECMAScript);
        std::string want_text = std::regex_replace(raw_want, volatile_fields, "\"$1\":\"volatile\"");
        std::string got_text = std::regex_replace(raw_got, volatile_fields, "\"$1\":\"volatile\"");
        want_text = std::regex_replace(want_text, refused_bytes, "\"bytes\":\"volatile\"");
        got_text = std::regex_replace(got_text, refused_bytes, "\"bytes\":\"volatile\"");
        auto want = ws::json::parse(want_text);
        auto got = ws::json::parse(got_text);
        ASSERT_TRUE(want) << want_text;
        ASSERT_TRUE(got) << got_text;
        EXPECT_EQ(got->dump(), want->dump());
    }
}


std::vector<std::string> commit_tree_calls(const std::string &root, const std::string &kind) {
    std::vector<std::string> calls;
    const std::filesystem::path dir = std::filesystem::path(root) / kind;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".args") continue;
        auto input = entry.path();
        input.replace_extension(".stdin");
        std::string call = ws::test::read_file(entry.path().string());
        call += ws::test::read_file(input.string());
        call = std::regex_replace(call, std::regex("\\\"taken\\\":\\\"[^\\\"]*\\\""), "\"taken\":\"masked\"");
        calls.push_back(std::move(call));
    }
    std::sort(calls.begin(), calls.end());
    return calls;
}

TEST(FolderShadow, CommitTreeCallsMatchGoRecorder) {
    require_fuse();
    ws::test::TempDir dir;
    const std::string fixture_root = dir("fixture");
    const std::string saved_root = dir("fixture-before-go");
    const std::string script = std::string(WS_REPO) + "/tests/gitstate/build_fixtures.py";
    ASSERT_EQ(::system(("python3 " + script + " " + fixture_root).c_str()), 0);
    std::filesystem::copy(fixture_root, saved_root, std::filesystem::copy_options::recursive);
    const std::string logs = dir("git-log");
    const std::string bin = dir("bin");
    std::filesystem::create_directories(bin);
    const std::string wrapper = bin + "/git";
    write_file(wrapper, "#!/bin/sh\nset -eu\ncase \" $* \" in\n*\" commit-tree \"*) d=\"${GITSTATE_GIT_LOG:?}/$GITSTATE_GIT_KIND\"; mkdir -p \"$d\"; f=$(mktemp \"$d/commit-tree.XXXXXX\"); printf '%s\\0' \"$@\" > \"$f.args\"; tee \"$f.stdin\" | exec /usr/bin/git \"$@\" ;;\n*) exec /usr/bin/git \"$@\" ;;\nesac\n", 0755);
    const char *old_path = ::getenv("PATH");
    const std::string saved_path = old_path == nullptr ? std::string() : old_path;
    ASSERT_EQ(::setenv("PATH", (bin + ":" + saved_path).c_str(), 1), 0);
    ASSERT_EQ(::setenv("GITSTATE_GIT_LOG", logs.c_str(), 1), 0);
    ASSERT_EQ(::setenv("GIT_AUTHOR_DATE", "2026-01-01T00:00:00Z", 1), 0);
    ASSERT_EQ(::setenv("GIT_COMMITTER_DATE", "2026-01-01T00:00:00Z", 1), 0);
    ASSERT_EQ(::setenv("GITSTATE_GIT_KIND", "go", 1), 0);
    const std::string overlay = dir("overlay.json");
    write_file(overlay, "{\"Replace\":{\"" + std::string(WS_REPO) + "/internal/engine/folder_shadow_job_recorder_test.go\":\"" + std::string(WS_REPO) + "/tests/gitstate/recorder_test.go\"}}\n", 0600);
    ASSERT_EQ(::system(("cd " + std::string(WS_REPO) + " && GITSTATE_FIXTURE_ROOT=" + fixture_root + " FOLDER_TEST_FUSE=" + std::string(kFuse) + " GO111MODULE=on go test -overlay " + overlay + " ./internal/engine -run TestFolderShadowJobRecordDifferential/clean -count=1").c_str()), 0);
    ASSERT_EQ(::setenv("GITSTATE_GIT_KIND", "cpp", 1), 0);
    std::filesystem::remove_all(fixture_root);
    std::filesystem::copy(saved_root, fixture_root, std::filesystem::copy_options::recursive);
    const std::string record_path = fixture_root + "/clean/folderRecord.json";
    auto folder = ws::parse_folder_record_json(ws::test::read_file(record_path), record_path);
    ASSERT_TRUE(folder) << folder.error().to_string();
    ws::ShadowRun run{.folder = *folder, .fuse_bin = kFuse, .store = folder->git->canonical + "/objects", .base = folder->git->base, .published = folder->pending->base};
    ASSERT_TRUE(ws::folder_shadow_job(run));
    ASSERT_EQ(::setenv("PATH", saved_path.c_str(), 1), 0);
    ::unsetenv("GITSTATE_GIT_LOG");
    ::unsetenv("GITSTATE_GIT_KIND");
    ::unsetenv("GIT_AUTHOR_DATE");
    ::unsetenv("GIT_COMMITTER_DATE");
    const auto go_calls = commit_tree_calls(logs, "go");
    const auto cpp_calls = commit_tree_calls(logs, "cpp");
    ASSERT_FALSE(go_calls.empty());
    EXPECT_EQ(cpp_calls, go_calls);
}

TEST(FolderShadow, UpperFilesKeepsAFifo) {
    ws::test::TempDir dir;
    const std::string upper = dir.path() + "/upper";
    ASSERT_EQ(::mkdir(upper.c_str(), 0755), 0);
    ASSERT_EQ(::mkfifo((upper + "/pipe").c_str(), 0644), 0);
    write_file(upper + "/a.txt", "a\n", 0644);
    auto files = ws::upper_files(upper);
    ASSERT_TRUE(files) << files.error().to_string();
    EXPECT_NE(std::find(files->begin(), files->end(), "pipe"), files->end()) << "fifo dropped";
    EXPECT_NE(std::find(files->begin(), files->end(), "a.txt"), files->end());
}

TEST(FolderShadow, PlantedGitWithoutModuleHeadRefuses) {
    require_fuse();
    ws::test::TempDir dir;
    Fixture f;
    shadow_fixture(dir.path(), f);
    write_file(f.folder.store + "/upper/rogue/.git", "gitdir: /nowhere\n", 0644);
    auto rep = ws::run_shadow(make_run(f));
    ASSERT_FALSE(rep);
    const std::string text = rep.error().to_string();
    EXPECT_NE(text.find("refused "), std::string::npos) << text;
    EXPECT_NE(text.find("a .git the client placed where the folder has no submodule"), std::string::npos) << text;
    EXPECT_NE(text.find("rogue/.git"), std::string::npos) << text;
}

TEST(FolderShadow, WaitsAsRecorded) {
    require_fuse();
    auto want = ws::json::parse(ws::test::read_file(kGold + "/waiting.json"));
    ASSERT_TRUE(want);
    ws::test::TempDir dir;
    const std::string elsewhere = dir.path() + "/elsewhere";
    std::filesystem::create_directories(elsewhere);
    git_id(elsewhere, {"init", "-q", "-b", "main"});
    write_file(elsewhere + "/x.txt", "x\n", 0644);
    git_id(elsewhere, {"add", "-A"});
    git_id(elsewhere, {"commit", "-qm", "foreign"});
    const std::string foreign = git_id(elsewhere, {"rev-parse", "HEAD"});
    ASSERT_EQ(foreign, want->field("foreign")->str()) << "the fixture moved";
    Fixture f;
    shadow_fixture(dir.path() + "/go", f);
    write_file(f.folder.git->repo + "/refs/heads/main", foreign + "\n", 0600);
    auto rep = ws::run_shadow(make_run(f));
    ASSERT_TRUE(rep) << rep.error().to_string();
    EXPECT_EQ(rep->waiting, want->field("waiting")->str());
    auto commit = ws::read_shadow_commit(f.folder);
    EXPECT_FALSE(commit) << "a waiting shadow wrote a ref";
}

std::string git_stdin(const std::string &git_dir, const std::string &input, const std::vector<std::string> &args) {
    int in_pipe[2];
    int out_pipe[2];
    int err_pipe[2];
    EXPECT_EQ(::pipe(in_pipe), 0);
    EXPECT_EQ(::pipe(out_pipe), 0);
    EXPECT_EQ(::pipe(err_pipe), 0);
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        ::dup2(in_pipe[0], 0);
        ::dup2(out_pipe[1], 1);
        ::dup2(err_pipe[1], 2);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        ::setenv("GIT_DIR", git_dir.c_str(), 1);
        ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
        ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
        ::setenv("GIT_AUTHOR_NAME", "a", 1);
        ::setenv("GIT_AUTHOR_EMAIL", "a@b", 1);
        ::setenv("GIT_COMMITTER_NAME", "a", 1);
        ::setenv("GIT_COMMITTER_EMAIL", "a@b", 1);
        ::unsetenv("GIT_WORK_TREE");
        ::unsetenv("GIT_OBJECT_DIRECTORY");
        std::vector<char *> av;
        av.push_back(const_cast<char *>("git"));
        std::vector<std::string> store = args;
        for (auto &a : store) {
            av.push_back(a.data());
        }
        av.push_back(nullptr);
        ::execvp(av[0], av.data());
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    std::size_t off = 0;
    while (off < input.size()) {
        const ssize_t n = ::write(in_pipe[1], input.data() + off, input.size() - off);
        if (n < 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(in_pipe[1]);
    std::string out, err;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(out_pipe[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    for (;;) {
        const ssize_t n = ::read(err_pipe[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        err.append(buf, static_cast<std::size_t>(n));
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << err;
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

std::string mk_commit(const std::string &canon, const std::string &scratch,
                      const std::vector<std::tuple<std::string, std::string, std::string>> &files,
                      const std::string &msg, const std::vector<std::string> &parents) {
    std::string spec;
    for (const auto &f : files) {
        const std::string blob_path = scratch + "/" + std::get<0>(f);
        write_file(blob_path, std::get<2>(f), 0644);
        const std::string oid = git_id(canon, {"hash-object", "-w", blob_path});
        spec += std::get<1>(f) + " blob " + oid + "\t" + std::get<0>(f) + "\n";
    }
    const std::string tree = git_stdin(canon, spec, {"mktree"});
    std::vector<std::string> args = {"commit-tree", tree, "-m", msg};
    for (const std::string &p : parents) {
        args.push_back("-p");
        args.push_back(p);
    }
    return git_id(canon, args);
}

TEST(GitState, RepoRunnerReadsStashNotesAndHelpers) {
    ws::test::TempDir dir;
    const std::string repo = dir("repo.git");
    const std::string canon = dir("canon.git");
    std::filesystem::create_directories(repo);
    std::filesystem::create_directories(canon);
    git_id(repo, {"init", "-q", "--bare"});
    git_id(canon, {"init", "-q", "--bare"});
    const std::string commit = mk_commit(repo, dir.path(), {{"a", "100644", "A\n"}}, "state", {});
    const std::string note = mk_commit(repo, dir.path(), {{"note", "100644", "N\n"}}, "note", {});
    git_id(repo, {"update-ref", "HEAD", commit});
    git_id(repo, {"update-ref", "refs/stash", commit});
    git_id(repo, {"update-ref", "refs/notes/test", note});
    ws::FolderRecord folder;
    folder.id = "f";
    folder.git = ws::FolderGit{};
    folder.git->repo = repo;
    folder.git->canonical = canon;
    folder.git->empty_hooks = dir("hooks");
    ws::GitStateRepo state{&folder, repo, {}, repo + "/objects", {canon + "/objects"}};
    EXPECT_EQ(state.rev("HEAD"), commit);
    EXPECT_EQ(state.stash(), std::vector<std::string>({commit}));
    EXPECT_EQ(state.notes(), std::vector<std::string>({note}));
    EXPECT_EQ(ws::git_state_unique_strings({"", commit, note, commit}), std::vector<std::string>({commit, note}));
    EXPECT_EQ(ws::git_state_first_n(commit, 12), commit.substr(0, 12));
    EXPECT_EQ(ws::git_state_waiting("objects of refs (deadbeef)"),
              "objects of refs (deadbeef): not in the service's repositories (the shadow repository, the canonical objects); "
              "the engine does not read the client's object store, so the folder waits for its next request, whose pack delivers them (ruling F8)");
    EXPECT_TRUE(ws::git_state_missing(state, {commit, commit}, {}).empty());
    ASSERT_TRUE(std::filesystem::remove(repo + "/objects/" + commit.substr(0, 2) + "/" + commit.substr(2)));
    EXPECT_EQ(ws::git_state_missing(state, {commit, commit}, {}), std::vector<std::string>({commit}));
}

TEST(GitState, HiddenEditsReadNoFollowViewFiles) {
    ws::test::TempDir dir;
    const std::string work = dir("work");
    std::filesystem::create_directories(work);
    git_id(work, {"init", "-q", "-b", "main"});
    write_file(work + "/assume.txt", "base assume\n", 0644);
    write_file(work + "/skip.txt", "base skip\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-qm", "base"});
    git_id(work, {"update-index", "--assume-unchanged", "assume.txt"});
    git_id(work, {"update-index", "--skip-worktree", "skip.txt"});
    write_file(work + "/assume.txt", "changed assume\n", 0644);
    write_file(work + "/skip.txt", "changed skip\n", 0644);
    ws::FolderRecord folder;
    folder.id = "f";
    folder.git = ws::FolderGit{};
    folder.git->repo = work + "/.git";
    folder.git->canonical = work + "/.git";
    folder.git->empty_hooks = dir("hooks");
    ws::GitStateRepo state{&folder, folder.git->repo, work, folder.git->repo + "/objects", {}};
    auto edits = ws::git_state_hidden(state, work, {});
    ASSERT_TRUE(edits) << edits.error().to_string();
    ASSERT_EQ(edits->size(), 2u);
    EXPECT_EQ((*edits)[0].path, "assume.txt");
    EXPECT_EQ((*edits)[0].mode, "100644");
    EXPECT_EQ((*edits)[0].data, "changed assume\n");
    EXPECT_EQ((*edits)[1].path, "skip.txt");
    EXPECT_EQ((*edits)[1].mode, "100644");
    EXPECT_EQ((*edits)[1].data, "changed skip\n");
    ASSERT_EQ(::unlink((work + "/skip.txt").c_str()), 0);
    auto missing = ws::git_state_hidden(state, work, {});
    ASSERT_TRUE(missing) << missing.error().to_string();
    ASSERT_EQ(missing->size(), 1u);
    EXPECT_EQ((*missing)[0].path, "assume.txt");
}

TEST(GitState, OwnCommitExcludesLandedPatch) {
    ws::test::TempDir dir;
    const std::string work = dir("work");
    std::filesystem::create_directories(work);
    git_id(work, {"init", "-q", "-b", "main"});
    write_file(work + "/a.txt", "base\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-qm", "base"});
    const std::string base = git_id(work, {"rev-parse", "HEAD"});
    git_id(work, {"branch", "published", base});
    write_file(work + "/a.txt", "same patch\n", 0644);
    git_id(work, {"commit", "-qam", "local patch"});
    const std::string local = git_id(work, {"rev-parse", "HEAD"});
    git_id(work, {"checkout", "-q", "published"});
    write_file(work + "/a.txt", "same patch\n", 0644);
    git_id(work, {"commit", "-qam", "published patch"});
    const std::string published = git_id(work, {"rev-parse", "HEAD"});
    ws::FolderRecord folder;
    folder.id = "f";
    folder.git = ws::FolderGit{};
    folder.git->repo = work + "/.git";
    folder.git->canonical = work + "/.git";
    folder.git->empty_hooks = dir("hooks");
    ws::GitStateRepo state{&folder, folder.git->repo, work, folder.git->repo + "/objects", {}};
    EXPECT_EQ(ws::git_state_own(state, {local}, published), "");
    git_id(work, {"checkout", "-q", local});
    write_file(work + "/b.txt", "local only\n", 0644);
    git_id(work, {"add", "-A"});
    git_id(work, {"commit", "-qm", "local only"});
    const std::string unlanded = git_id(work, {"rev-parse", "HEAD"});
    EXPECT_EQ(ws::git_state_own(state, {unlanded}, published), unlanded);
}

TEST(GitState, SubmoduleMissingRepositoryMatchesGoReason) {
    ws::test::TempDir dir;
    const std::string work = dir("work");
    std::filesystem::create_directories(work + "/sub/.git");
    git_id(work, {"init", "-q", "-b", "main"});
    write_file(work + "/a", "a\n", 0644);
    git_id(work, {"add", "a"});
    git_id(work, {"commit", "-qm", "base"});
    const std::string link = git_id(work, {"rev-parse", "HEAD"});
    git_id(work, {"update-index", "--add", "--cacheinfo", "160000," + link + ",sub"});
    ws::FolderRecord folder;
    folder.id = "f";
    folder.git = ws::FolderGit{};
    folder.git->repo = work + "/.git";
    folder.git->canonical = work + "/.git";
    folder.git->empty_hooks = dir("hooks");
    ws::GitStateRepo state{&folder, folder.git->repo, work, folder.git->repo + "/objects", {}};
    std::vector<ws::GitStateParent> parents;
    std::vector<std::string> actual;
    auto result = ws::git_state_submodules(state, work, parents, actual);
    ASSERT_TRUE(result) << result.error().to_string();
    EXPECT_TRUE(parents.empty());
    EXPECT_EQ(actual, std::vector<std::string>({"the submodule sub is checked out but its repository is not in the folder's"}));
}

TEST(FolderShadow, ExcludesPublishedLineNotTheBase) {
    require_fuse();
    ws::test::TempDir dir;
    const std::string d = dir.path();
    const std::string canon = d + "/canon.git";
    std::filesystem::create_directories(canon);
    git_id(canon, {"init", "-q", "--bare"});
    const std::string rootc =
        mk_commit(canon, d, {{"a.txt", "100644", "A\n"}}, "root", {});
    const std::string base = mk_commit(canon, d, {{"a.txt", "100644", "A\n"}, {"x.txt", "100644", "X\n"}},
                                       "base on a side line", {rootc});
    const std::string published =
        mk_commit(canon, d, {{"a.txt", "100644", "A\n"}, {"p.txt", "100644", "P\n"}}, "published", {rootc});
    git_id(canon, {"update-ref", "refs/heads/published", published});
    const std::string repo = d + "/p/folders/f.git";
    std::filesystem::create_directories(repo);
    git_id(repo, {"init", "-q", "--bare"});
    std::filesystem::create_directories(repo + "/objects/info");
    write_file(repo + "/objects/info/alternates", canon + "/objects\n", 0600);
    git_id(repo, {"update-ref", "HEAD", base});
    git_id(repo, {"read-tree", base});
    const std::string lower = d + "/lower";
    std::filesystem::create_directories(lower);
    {
        int pipefd[2];
        ASSERT_EQ(::pipe(pipefd), 0);
        const pid_t arch = ::fork();
        ASSERT_GE(arch, 0);
        if (arch == 0) {
            ::dup2(pipefd[1], 1);
            ::close(pipefd[0]);
            ::setenv("GIT_DIR", canon.c_str(), 1);
            ::execlp("git", "git", "archive", base.c_str(), nullptr);
            _exit(127);
        }
        ::close(pipefd[1]);
        const pid_t untar = ::fork();
        ASSERT_GE(untar, 0);
        if (untar == 0) {
            ::dup2(pipefd[0], 0);
            ::execlp("tar", "tar", "-x", "-C", lower.c_str(), nullptr);
            _exit(127);
        }
        ::close(pipefd[0]);
        int st = 0;
        ::waitpid(arch, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        ::waitpid(untar, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    const std::string hooks = d + "/hooks";
    std::filesystem::create_directories(hooks);
    std::filesystem::create_directories(d + "/store/upper");
    const std::string blob = git_id(canon, {"rev-parse", published + ":p.txt"});
    std::filesystem::remove(canon + "/objects/" + blob.substr(0, 2) + "/" + blob.substr(2));
    std::filesystem::create_directories(repo + "/refs/heads");
    write_file(repo + "/refs/heads/at-tip", published + "\n", 0600);
    ws::ShadowRun run;
    run.folder.id = "f";
    run.folder.project = "p";
    run.folder.store = d + "/store";
    run.folder.lowers = {lower};
    run.folder.max_upper_bytes = 64 << 20;
    ws::FolderGit git;
    git.repo = repo;
    git.empty_hooks = hooks;
    git.canonical = canon;
    git.base = base;
    run.folder.git = git;
    run.fuse_bin = kFuse;
    run.store = canon + "/objects";
    run.base = base;
    run.published = published;
    auto rep = ws::run_shadow(run);
    ASSERT_TRUE(rep) << rep.error().to_string();
    EXPECT_TRUE(rep->waiting.empty()) << rep->waiting;
}

TEST(FolderShadow, BoundaryIsThePublishedTip) {
    require_fuse();
    ws::test::TempDir dir;
    const std::string d = dir.path();
    const std::string canon = d + "/canon.git";
    std::filesystem::create_directories(std::filesystem::path(canon).parent_path());
    git_id(d, {"init", "-q", "--bare", canon});
    const std::string published = mk_commit(canon, d, {{"a.txt", "100644", "A\n"}}, "published", {});
    git_id(canon, {"update-ref", "refs/heads/published", published});
    std::filesystem::create_directories(d + "/store");
    const std::string sent = d + "/store/sent.git";
    std::filesystem::create_directories(sent);
    git_id(sent, {"init", "-q", "--bare"});
    std::filesystem::create_directories(sent + "/objects/info");
    write_file(sent + "/objects/info/alternates", canon + "/objects\n", 0600);
    const std::string offline =
        mk_commit(sent, d, {{"a.txt", "100644", "A\n"}, {"b.txt", "100644", "B\n"}}, "offline base", {published});
    const std::string repo = d + "/p/folders/f.git";
    std::filesystem::create_directories(repo);
    git_id(repo, {"init", "-q", "--bare"});
    std::filesystem::create_directories(repo + "/objects/info");
    write_file(repo + "/objects/info/alternates", sent + "/objects\n", 0600);
    git_id(repo, {"update-ref", "HEAD", offline});
    git_id(repo, {"read-tree", offline});
    const std::string lower = d + "/lower";
    std::filesystem::create_directories(lower);
    {
        int pipefd[2];
        ASSERT_EQ(::pipe(pipefd), 0);
        const pid_t arch = ::fork();
        ASSERT_GE(arch, 0);
        if (arch == 0) {
            ::dup2(pipefd[1], 1);
            ::close(pipefd[0]);
            ::setenv("GIT_DIR", sent.c_str(), 1);
            ::execlp("git", "git", "archive", offline.c_str(), nullptr);
            _exit(127);
        }
        ::close(pipefd[1]);
        const pid_t untar = ::fork();
        ASSERT_GE(untar, 0);
        if (untar == 0) {
            ::dup2(pipefd[0], 0);
            ::execlp("tar", "tar", "-x", "-C", lower.c_str(), nullptr);
            _exit(127);
        }
        ::close(pipefd[0]);
        int st = 0;
        ::waitpid(arch, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        ::waitpid(untar, &st, 0);
        ASSERT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    write_file(d + "/store/upper/c.txt", "C\n", 0600);
    const std::string hooks = d + "/hooks";
    std::filesystem::create_directories(hooks);
    ws::ShadowRun run;
    run.folder.id = "f";
    run.folder.project = "p";
    run.folder.store = d + "/store";
    run.folder.lowers = {lower};
    run.folder.max_upper_bytes = 64 << 20;
    run.folder.pending = ws::FolderPending{};
    run.folder.pending->op = "shadow";
    run.folder.pending->base = published;
    ws::FolderGit git;
    git.repo = repo;
    git.empty_hooks = hooks;
    git.canonical = canon;
    git.base = offline;
    git.sent_objects = sent;
    run.folder.git = git;
    run.fuse_bin = kFuse;
    run.base = offline;
    run.published = published;
    auto job = ws::folder_shadow_job(run, {});
    ASSERT_TRUE(job) << job.error().to_string();
    EXPECT_TRUE(job->waiting.empty()) << job->waiting;
    EXPECT_FALSE(job->refused);
    auto rec = ws::read_shadow_commit(run.folder);
    ASSERT_TRUE(rec) << rec.error().to_string();
    auto parsed = ws::json::parse(rec->record_json);
    ASSERT_TRUE(parsed) << rec->record_json;
    EXPECT_EQ(parsed->field("base")->str(), offline);
    std::filesystem::remove_all(sent);
    std::filesystem::remove(repo + "/objects/info/alternates");
    auto after = ws::read_shadow_commit(run.folder);
    EXPECT_TRUE(after) << (after ? std::string() : after.error().to_string());
}

int child_status(const std::function<int()> &body, const std::vector<std::pair<std::string, std::string>> &env) {
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid == 0) {
        for (const auto &kv : env) {
            ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
        }
        const int rc = body();
        _exit(rc);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return -WTERMSIG(status);
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

ws::FolderRecord bare_folder(const std::string &root) {
    ws::FolderRecord folder;
    folder.id = "f";
    folder.project = "p";
    folder.store = root + "/store";
    ws::FolderGit git;
    git.repo = root + "/p/folders/f.git";
    git.canonical = root + "/p/canon.git";
    git.empty_hooks = root + "/hooks";
    folder.git = git;
    std::filesystem::create_directories(root + "/p/shadows/f.git");
    std::filesystem::create_directories(root + "/state/folders");
    return folder;
}

TEST(FolderShadow, RemoveKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    write_file(dir.path() + "/p/shadows/f.git/HEAD", "ref: refs/heads/main\n", 0644);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-remove-journaled"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    const auto run = [&] {
        auto r = ws::remove_folder(layout, folder, {});
        return r ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_remove_path(layout, "f")));
    const int second = child_status(run, env);
    EXPECT_EQ(second, 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(ws::folder_remove_path(layout, "f")));
    EXPECT_FALSE(std::filesystem::exists(dir.path() + "/p/shadows/f.git"));
}

TEST(FolderShadow, RestoreKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    std::filesystem::remove_all(dir.path() + "/p/shadows");
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-restore-journaled"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    const auto run = [&] {
        auto r = ws::restore_lost(layout, folder, "upper gone", {});
        return r && *r == "lost" ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
    const int second = child_status(run, env);
    EXPECT_EQ(second, 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
}

TEST(FolderShadow, RestoreViewKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    const std::string shadow = dir.path() + "/p/shadows/f.git";
    git_id(shadow, {"init", "-q", "--bare"});
    const std::string tree = git_stdin(shadow, "", {"mktree"});
    const std::string commit =
        git_stdin(shadow, "overlayfs-pipeline folder shadow f\n\n{}\n", {"commit-tree", tree});
    git_id(shadow, {"update-ref", "refs/overlayfs-pipeline/shadow/f", commit});
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-restore-view"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    ws::RestoreHost host;
    host.prepare_view = [](ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };
    host.start_mount = [](const ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };
    const auto run = [&] {
        auto r = ws::restore_lost(layout, folder, "upper gone", host);
        return r && *r == "restored" ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
    const int second = child_status(run, env);
    EXPECT_EQ(second, 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
}

TEST(FolderShadow, RemoveStoreKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    write_file(dir.path() + "/p/shadows/f.git/HEAD", "ref: refs/heads/main\n", 0644);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-remove-store-removed"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    const auto run = [&] {
        auto r = ws::remove_folder(layout, folder, {});
        return r ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(dir.path() + "/p/shadows/f.git"));
    EXPECT_EQ(child_status(run, env), 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(dir.path() + "/p/shadows/f.git"));
    EXPECT_FALSE(std::filesystem::exists(ws::folder_remove_path(layout, "f")));
}

TEST(FolderShadow, RemoveRecordKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-remove-record-removed"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    const auto run = [&] {
        auto r = ws::remove_folder(layout, folder, {});
        return r ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_remove_path(layout, "f")));
    EXPECT_EQ(child_status(run, env), 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(ws::folder_remove_path(layout, "f")));
}

TEST(FolderShadow, RestoreRecordedKillConverges) {
    ws::test::TempDir dir;
    const std::string once = dir.path() + "/once";
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    ws::FolderRecord folder = bare_folder(dir.path());
    const std::string shadow = dir.path() + "/p/shadows/f.git";
    git_id(shadow, {"init", "-q", "--bare"});
    const std::string tree = git_stdin(shadow, "", {"mktree"});
    const std::string commit =
        git_stdin(shadow, "overlayfs-pipeline folder shadow f\n\n{}\n", {"commit-tree", tree});
    git_id(shadow, {"update-ref", "refs/overlayfs-pipeline/shadow/f", commit});
    ws::RestoreHost host;
    host.prepare_view = [](ws::FolderRecord &) -> std::expected<void, ws::IoError> { return {}; };
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-restore-recorded"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    const auto run = [&] {
        auto r = ws::restore_lost(layout, folder, "upper gone", host);
        return r && *r == "restored" ? 0 : 1;
    };
    const int first = child_status(run, env);
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
    EXPECT_EQ(child_status(run, env), 0);
#else
    EXPECT_EQ(first, 0);
#endif
    EXPECT_FALSE(std::filesystem::exists(ws::folder_restore_path(layout, "f")));
}

// R13: shadow_exec_capture is the exec the shadow job uses. ENV is the whole
// environment and the child chdirs to / and leads its own session.
TEST(FolderShadow, ExecChildLeadsItsOwnSession) {
    ws::test::TempDir dir;
    const std::string sid_path = dir("sid");
    const std::string env_path = dir("env");
    const std::string cwd_path = dir("cwd");
    const std::string program = dir("program");
    {
        std::ofstream out(program);
        out << "#!/usr/bin/python3\n"
            << "import os\n"
            << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n"
            << "open('" << cwd_path << "', 'w').write(os.getcwd() + '\\n')\n"
            << "open('" << env_path << "', 'w').write(''.join(f'{k}={v}\\n' for k, v in os.environ.items()))\n";
    }
    ASSERT_EQ(::chmod(program.c_str(), 0755), 0);
    ASSERT_EQ(::setenv("WS_R13_PARENT_ONLY", "secret", 1), 0);
    const ws::ShadowCaptured ran =
        ws::shadow_exec_capture({program}, {"PATH=/usr/bin", "WS_R13_MARKER=present"}, {});
    ::unsetenv("WS_R13_PARENT_ONLY");
    ASSERT_EQ(ran.code, 0) << ran.err;
    std::ifstream sid_in(sid_path);
    long sid = -1;
    sid_in >> sid;
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    EXPECT_GT(sid, 0);
    EXPECT_NE(sid, self);
    const std::string cwd = ws::test::read_file(cwd_path);
    EXPECT_EQ(cwd, "/\n") << cwd;
    const std::string seen = ws::test::read_file(env_path);
    EXPECT_NE(seen.find("WS_R13_MARKER=present"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("WS_R13_PARENT_ONLY"), std::string::npos) << seen;
}

} // namespace
