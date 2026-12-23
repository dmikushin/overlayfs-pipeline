// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the behaviours in internal/engine/folder_gitview_test.go that the
// folder repository and git view own, plus argv equality with the Go builders
// and byte equality with the git-dir goldens those writers emit.

#include "core/folder_repo.hpp"

#include "support.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <fstream>
#include <string>
#include <type_traits>

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR"
#endif

namespace {

std::string slurp(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_file(const std::string &path, const std::string &body) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << body;
}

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
    const std::string raw = ws::test::read_file(std::string(WS_FORMATS_DIR) + "/" + name + ".golden");
    EXPECT_FALSE(raw.empty()) << name;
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

ws::FolderRecord fixture(const std::string &root) {
    ws::FolderRecord folder;
    folder.id = "f";
    folder.store = root + "/store";
    ws::FolderGit git;
    git.repo = root + "/p/folders/f.git";
    git.empty_hooks = root + "/p/empty-hooks";
    git.canonical = root + "/canon.git";
    folder.git = std::move(git);
    const std::string repo = folder.git->repo;
    for (const char *dir : {"refs/heads", "objects/info", "logs/refs", "modules/sub/refs/heads", "modules/sub/objects"}) {
        std::filesystem::create_directories(repo + "/" + dir);
    }
    write_file(repo + "/HEAD", "1111111111111111111111111111111111111111\n");
    write_file(repo + "/index", "INDEX");
    write_file(repo + "/refs/heads/main", "2222222222222222222222222222222222222222\n");
    write_file(repo + "/logs/refs/stash", "stash log\n");
    write_file(repo + "/config", "[core]\n\tfsmonitor = touch /x\n");
    write_file(repo + "/commondir", "/elsewhere\n");
    write_file(repo + "/objects/info/alternates", "/elsewhere/objects\n");
    write_file(repo + "/modules/sub/HEAD", "3333333333333333333333333333333333333333\n");
    write_file(repo + "/modules/sub/config", "[extensions]\n\tpartialClone = origin\n");
    write_file(repo + "/modules/sub/index", "SUBINDEX");
    return folder;
}

std::string git_out(const std::string &dir, const std::string &stdin_bytes, const std::vector<std::string> &args) {
    int in_pipe[2];
    int out_pipe[2];
    EXPECT_EQ(::pipe(in_pipe), 0);
    EXPECT_EQ(::pipe(out_pipe), 0);
    const pid_t child = ::fork();
    EXPECT_GE(child, 0);
    if (child == 0) {
        ::dup2(in_pipe[0], 0);
        ::dup2(out_pipe[1], 1);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::setenv("GIT_DIR", dir.c_str(), 1);
        ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
        ::setenv("GIT_CONFIG_SYSTEM", "/dev/null", 1);
        std::vector<char *> argv;
        argv.push_back(const_cast<char *>("git"));
        for (const std::string &a : args) {
            argv.push_back(const_cast<char *>(a.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    std::size_t off = 0;
    while (off < stdin_bytes.size()) {
        const ssize_t n = ::write(in_pipe[1], stdin_bytes.data() + off, stdin_bytes.size() - off);
        if (n < 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(in_pipe[1]);
    std::string out;
    char buf[512];
    for (;;) {
        const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(out_pipe[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << out;
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

} // namespace

TEST(FolderRepo, ServiceGitArgvMatchesGo) {
    ws::FolderRecord folder;
    folder.id = "f";
    ws::FolderGit git;
    git.empty_hooks = "/hooks";
    git.canonical = "/canon";
    git.sent_objects = "/sent";
    folder.git = std::move(git);
    const std::vector<std::string> args = {"read-tree", "abc"};
    const std::vector<std::string> want = {"-c", "core.hooksPath=/hooks", "-c", "core.fsmonitor=false",
                                           "-c", "safe.directory=*", "-c", "protocol.allow=never",
                                           "read-tree", "abc"};
    EXPECT_EQ(ws::service_git_argv(folder, args), want);
    EXPECT_EQ(ws::shadow_git_argv({"init", "-q", "--bare", "/tmp/s"}),
              (std::vector<std::string>{"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "init", "-q",
                                        "--bare", "/tmp/s"}));
    EXPECT_EQ(ws::unset_module_worktree_argv("/r/modules/sub/config"),
              (std::vector<std::string>{"config", "-f", "/r/modules/sub/config", "--unset-all", "core.worktree"}));
    const auto alts = ws::folder_alternates(folder);
    ASSERT_EQ(alts.size(), 2u);
    EXPECT_EQ(alts[0], "/canon/objects");
    EXPECT_EQ(alts[1], "/sent/objects");
    const auto protect = ws::folder_git_protect();
    EXPECT_NE(std::find(protect.begin(), protect.end(), "objects/info/alternates"), protect.end());
    EXPECT_NE(std::find(protect.begin(), protect.end(),
                        std::string("objects/*/") + std::string(ws::kObjectsLinkGuard)),
              protect.end());
}

TEST(FolderRepo, ConfigAndAlternatesMatchTemplate) {
    const std::string hooks = "/corpus/projects/p/empty-hooks";
    const std::string cfg = ws::folder_repo_config(hooks);
    EXPECT_EQ(cfg, std::string("[core]\n"
                               "\trepositoryformatversion = 0\n"
                               "\tfilemode = true\n"
                               "\tbare = false\n"
                               "\tlogallrefupdates = true\n"
                               "\thooksPath = ") +
                       hooks + "\n\tfsmonitor = false\n[gc]\n\tauto = 0\n[submodule]\n\tactive = .\n");
    EXPECT_EQ(std::string(ws::kGitStore) + "/objects\n", "/git-store/objects\n");
}

// TestSanitizeKeepsRightFiles (folder_safepath_test.go): the engine sanitizes a
// repository that is mounted, and the fork keeps a name's inode for the life of
// the mount. A right file stays the same file; a wrong one, or one with another
// mode, is replaced.
TEST(FolderRepo, SanitizeKeepsRightFiles) {
    ws::test::TempDir tmp;
    const std::string repo = tmp.path() + "/repo";
    std::filesystem::create_directories(repo);
    const auto sanitize = [&] {
        const auto done = ws::sanitize_folder_repo(repo, "/hooks");
        ASSERT_TRUE(done.has_value()) << done.error().to_string();
    };
    ASSERT_NO_FATAL_FAILURE(sanitize());
    for (const std::string rel : {"config", "objects/info/alternates"}) {
        SCOPED_TRACE(rel);
        const std::string path = repo + "/" + rel;
        const std::string right = slurp(path);
        ASSERT_FALSE(right.empty());
        // Held open, so the filesystem cannot give its number to a new file.
        const int held = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        ASSERT_GE(held, 0);
        ASSERT_NO_FATAL_FAILURE(sanitize());
        struct stat before {};
        struct stat after {};
        EXPECT_EQ(::fstat(held, &before), 0);
        EXPECT_EQ(::stat(path.c_str(), &after), 0);
        ::close(held);
        EXPECT_EQ(before.st_dev, after.st_dev);
        EXPECT_EQ(before.st_ino, after.st_ino) << "it was right and was replaced";

        std::string wrong = right;
        wrong[0] = static_cast<char>(wrong[0] ^ 1);
        write_file(path, wrong);
        ASSERT_NO_FATAL_FAILURE(sanitize());
        EXPECT_EQ(slurp(path), right) << "wrong content of the same size stayed";

        ASSERT_EQ(::chmod(path.c_str(), 0666), 0);
        ASSERT_NO_FATAL_FAILURE(sanitize());
        ASSERT_EQ(::stat(path.c_str(), &after), 0);
        EXPECT_EQ(after.st_mode & 07777, 0600u);

        // The mode is the writer's, not what the umask leaves of it.
        write_file(path, wrong);
        const mode_t umask_before = ::umask(0277);
        const auto done = ws::sanitize_folder_repo(repo, "/hooks");
        ::umask(umask_before);
        ASSERT_TRUE(done.has_value()) << done.error().to_string();
        ASSERT_EQ(::stat(path.c_str(), &after), 0);
        EXPECT_EQ(after.st_mode & 07777, 0600u);
    }
}

TEST(FolderGitView, CopiesStateNotConfig) {
    ws::test::TempDir dir;
    auto folder = fixture(dir.path());
    auto view = ws::build_folder_git_view(folder);
    ASSERT_TRUE(view) << view.error().to_string();
    EXPECT_EQ(*view, ws::git_view_path(folder));
    EXPECT_FALSE(view->starts_with(folder.git->repo + "/"));
    EXPECT_EQ(slurp(*view + "/HEAD"), "1111111111111111111111111111111111111111\n");
    EXPECT_EQ(slurp(*view + "/index"), "INDEX");
    EXPECT_EQ(slurp(*view + "/refs/heads/main"), "2222222222222222222222222222222222222222\n");
    EXPECT_EQ(slurp(*view + "/logs/refs/stash"), "stash log\n");
    EXPECT_EQ(slurp(*view + "/modules/sub/HEAD"), "3333333333333333333333333333333333333333\n");
    EXPECT_EQ(slurp(*view + "/modules/sub/index"), "SUBINDEX");
    EXPECT_EQ(slurp(*view + "/config"), ws::folder_repo_config(folder.git->empty_hooks));
    EXPECT_EQ(slurp(*view + "/modules/sub/config"), ws::folder_repo_config(folder.git->empty_hooks));
    EXPECT_FALSE(std::filesystem::exists(*view + "/commondir"));
    const std::string shadow_objs = ws::shadow_repo(folder) + "/objects\n";
    EXPECT_EQ(slurp(*view + "/objects/info/alternates"), shadow_objs);
    EXPECT_EQ(slurp(*view + "/modules/sub/objects/info/alternates"), shadow_objs);
}

TEST(FolderGitView, ReadsNoClientObjects) {
    ws::test::TempDir dir;
    auto folder = fixture(dir.path());
    const std::string other = dir.path() + "/other.git";
    git_out(other, "", {"init", "-q", "--bare", other});
    const std::string blob = git_out(other, "OTHER FOLDER SECRET\n", {"hash-object", "-w", "--stdin"});
    ASSERT_EQ(blob.size(), 40u);
    ASSERT_EQ(::symlink((other + "/objects/" + blob.substr(0, 2)).c_str(),
                        (folder.git->repo + "/objects/" + blob.substr(0, 2)).c_str()),
              0);
    const std::string probe = dir.path() + "/probe.git";
    git_out(probe, "", {"init", "-q", "--bare", probe});
    write_file(probe + "/objects/info/alternates", folder.git->repo + "/objects\n");
    EXPECT_EQ(git_out(probe, "", {"cat-file", "-p", blob}), "OTHER FOLDER SECRET");
    auto view = ws::build_folder_git_view(folder);
    ASSERT_TRUE(view) << view.error().to_string();
    auto got = ws::service_git_output(folder, *view, {"cat-file", "-p", blob});
    EXPECT_FALSE(got) << "a job's git on the view read the client's linked object: " << *got;
    const auto &argv = ws::last_git_argv();
    ASSERT_GE(argv.size(), 9u);
    EXPECT_EQ(argv[0], "git");
    EXPECT_EQ(std::vector<std::string>(argv.begin() + 1, argv.end()),
              ws::service_git_argv(folder, {"cat-file", "-p", blob}));
}

TEST(FolderGitView, RefusesSymlinks) {
    for (const char *link : {"index", "refs/heads", "modules/sub/index", "logs"}) {
        ws::test::TempDir dir;
        auto folder = fixture(dir.path());
        const std::string outside = dir.path() + "/outside";
        std::filesystem::create_directories(outside);
        write_file(outside + "/stash", "ENGINE SECRET");
        const std::string p = folder.git->repo + "/" + link;
        std::filesystem::remove_all(p);
        ASSERT_EQ(::symlink(outside.c_str(), p.c_str()), 0) << link;
        auto view = ws::build_folder_git_view(folder);
        ASSERT_FALSE(view) << link;
        EXPECT_NE(view.error().to_string().find("symbolic link"), std::string::npos) << view.error().to_string();
    }
}

TEST(FolderGitView, SyncBackNoFollow) {
    ws::test::TempDir dir;
    auto folder = fixture(dir.path());
    auto view = ws::build_folder_git_view(folder);
    ASSERT_TRUE(view) << view.error().to_string();
    write_file(*view + "/HEAD", "4444444444444444444444444444444444444444\n");
    std::filesystem::create_directories(*view + "/objects/ab");
    write_file(*view + "/objects/ab/cdef", "OBJ");
    const std::string victim = dir.path() + "/victim";
    write_file(victim, "ENGINE FILE");
    std::filesystem::remove(folder.git->repo + "/HEAD");
    ASSERT_EQ(::symlink(victim.c_str(), (folder.git->repo + "/HEAD").c_str()), 0);
    auto refused = ws::sync_back_folder_git_view(folder, *view);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().to_string().find("HEAD is or passes through a symbolic link"), std::string::npos)
        << refused.error().to_string();
    EXPECT_EQ(slurp(victim), "ENGINE FILE");
    std::filesystem::remove(folder.git->repo + "/HEAD");
    auto wrote = ws::sync_back_folder_git_view(folder, *view);
    ASSERT_TRUE(wrote) << wrote.error().to_string();
    EXPECT_EQ(slurp(folder.git->repo + "/HEAD"), "4444444444444444444444444444444444444444\n");
    EXPECT_EQ(slurp(folder.git->repo + "/objects/ab/cdef"), "OBJ");
    const std::string outside = dir.path() + "/outside-objects";
    std::filesystem::create_directories(outside);
    std::filesystem::remove_all(folder.git->repo + "/objects");
    ASSERT_EQ(::symlink(outside.c_str(), (folder.git->repo + "/objects").c_str()), 0);
    auto through = ws::sync_back_folder_git_view(folder, *view);
    ASSERT_FALSE(through);
    EXPECT_NE(through.error().to_string().find("symbolic link"), std::string::npos) << through.error().to_string();
    EXPECT_TRUE(std::filesystem::is_empty(outside));
}

TEST(FolderRepoHead, ReadsFilesOnly) {
    const std::string a = "1111111111111111111111111111111111111111";
    const std::string b = "2222222222222222222222222222222222222222";
    ws::test::TempDir dir;
    const std::string repo = dir.path() + "/repo";
    const std::string evil = dir.path() + "/evil";
    std::filesystem::create_directories(repo + "/refs/heads");
    std::filesystem::create_directories(evil + "/refs/heads");
    write_file(repo + "/HEAD", "ref: refs/heads/m\n");
    write_file(repo + "/commondir", evil + "\n");
    write_file(evil + "/refs/heads/m", b + "\n");
    write_file(repo + "/packed-refs", "# pack-refs with: peeled\n" + a + " refs/heads/m\n");
    EXPECT_EQ(ws::folder_repo_head(repo), a);
    write_file(repo + "/refs/heads/m", a + "\n");
    EXPECT_EQ(ws::folder_repo_head(repo), a);
    std::filesystem::remove(repo + "/refs/heads/m");
    ASSERT_EQ(::symlink((evil + "/refs/heads/m").c_str(), (repo + "/refs/heads/m").c_str()), 0);
    EXPECT_EQ(ws::folder_repo_head(repo), "");
    write_file(repo + "/HEAD", b + "\n");
    EXPECT_EQ(ws::folder_repo_head(repo), b);
}

TEST(FolderRepo, EnsureShadowSweepsDeadCreatorTemp) {
    ws::test::TempDir dir;
    auto folder = fixture(dir.path());
    folder.git->canonical = dir.path() + "/canon.git";
    git_out(folder.git->canonical, "", {"init", "-q", "--bare", folder.git->canonical});
    const std::string repo = ws::shadow_repo(folder);
    std::filesystem::create_directories(std::filesystem::path(repo).parent_path());
    const std::string dead = repo + ".tmp-1";
    std::filesystem::create_directories(dead);
    write_file(dead + "/keep", "x");
    auto made = ws::ensure_shadow_repo(folder);
    ASSERT_TRUE(made) << made.error().to_string();
    EXPECT_TRUE(std::filesystem::is_directory(repo));
    EXPECT_FALSE(std::filesystem::exists(dead));
    EXPECT_EQ(slurp(repo + "/objects/info/alternates"), folder.git->canonical + "/objects\n");
    const auto &argv = ws::last_git_argv();
    EXPECT_EQ(std::vector<std::string>(argv.begin() + 1, argv.end()),
              ws::shadow_git_argv({"config", "gc.auto", "0"}));
}

TEST(FolderRepo, GoldensMatchGoWriters) {
    const std::string head = golden_body("git-head");
    const std::string config = golden_body("git-config");
    const std::string alternates = golden_body("git-alternates");
    const std::string gitdir = golden_body("folder-gitdir");
    const std::string folder_head = golden_body("folder-head");
    ASSERT_FALSE(head.empty());
    ws::test::TempDir dir;
    // Same layout corpusConfig uses, so /corpus substitution matches the golden.
    const std::string corpus = dir.path();
    ws::FolderRecord folder;
    folder.id = "f";
    folder.store = corpus + "/root/folders/f";
    ws::FolderGit git;
    git.repo = corpus + "/projects/p/folders/f.git";
    git.empty_hooks = corpus + "/projects/p/empty-hooks";
    git.canonical = corpus + "/projects/canon.git";
    folder.git = std::move(git);
    std::filesystem::create_directories(folder.store + "/upper");
    git_out(folder.git->canonical, "", {"init", "-q", "--bare", folder.git->canonical});
    const std::string tree = git_out(folder.git->canonical, "", {"mktree"});
    ASSERT_EQ(::setenv("GIT_AUTHOR_NAME", "overlayfs-pipeline", 1), 0);
    ASSERT_EQ(::setenv("GIT_AUTHOR_EMAIL", "overlayfs-pipeline@localhost", 1), 0);
    ASSERT_EQ(::setenv("GIT_AUTHOR_DATE", "2026-12-08T10:00:00Z", 1), 0);
    ASSERT_EQ(::setenv("GIT_COMMITTER_NAME", "overlayfs-pipeline", 1), 0);
    ASSERT_EQ(::setenv("GIT_COMMITTER_EMAIL", "overlayfs-pipeline@localhost", 1), 0);
    ASSERT_EQ(::setenv("GIT_COMMITTER_DATE", "2026-12-08T10:00:00Z", 1), 0);
    const std::string oid = git_out(folder.git->canonical, "", {"commit-tree", tree, "-m", "corpus"});
    auto built = ws::build_folder_repo(folder, oid);
    ASSERT_TRUE(built) << built.error().to_string();
    EXPECT_EQ(slurp(folder.git->repo + "/HEAD"), replace_all(head, "/corpus", corpus));
    EXPECT_EQ(slurp(folder.git->repo + "/config"), replace_all(config, "/corpus", corpus));
    EXPECT_EQ(slurp(folder.git->repo + "/objects/info/alternates"), alternates);
    EXPECT_EQ(slurp(folder.store + "/upper/.git"), replace_all(gitdir, "/corpus", corpus));
    const auto &argv = ws::last_git_argv();
    // No modules, so unset is skipped and the last git build_folder_repo ran is read-tree.
    EXPECT_EQ(std::vector<std::string>(argv.begin() + 1, argv.end()),
              ws::service_git_argv(folder, {"read-tree", oid}));
    auto head_wrote = ws::write_folder_head(folder, {oid});
    ASSERT_TRUE(head_wrote) << head_wrote.error().to_string();
    EXPECT_EQ(slurp(ws::shadow_repo(folder) + "/overlayfs-pipeline-folder-head"), folder_head);
}

// R13: service_git_run is the git the folder repository starts. ENV is the
// child's whole environment (a parent-only variable must not appear) and the
// child leads its own session.
TEST(FolderRepo, GitChildLeadsItsOwnSession) {
    ws::test::TempDir dir;
    const std::string sid_path = dir("sid");
    const std::string env_path = dir("env");
    const std::string cwd_path = dir("cwd");
    const std::string bindir = dir("bin");
    std::filesystem::create_directories(bindir);
    {
        std::ofstream script(bindir + "/git");
        script << "#!/usr/bin/python3\n"
               << "import os\n"
               << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n"
               << "open('" << cwd_path << "', 'w').write(os.getcwd() + '\\n')\n"
               << "open('" << env_path << "', 'w').write(''.join(f'{k}={v}\\n' for k, v in os.environ.items()))\n";
    }
    ASSERT_EQ(::chmod((bindir + "/git").c_str(), 0755), 0);
    ASSERT_EQ(::setenv("WS_R13_PARENT_ONLY", "secret", 1), 0);
    // glibc execvpe searches this process's PATH, not the env list passed to
    // service_git_run. The child's environment is still that list alone.
    const char *old_path = ::getenv("PATH");
    const std::string saved = old_path == nullptr ? std::string() : old_path;
    ASSERT_EQ(::setenv("PATH", (bindir + ":/usr/bin").c_str(), 1), 0);
    const std::vector<std::string> env = {"PATH=" + bindir + ":/usr/bin", "WS_R13_MARKER=present"};
    const ws::GitRan ran = ws::service_git_run({"--version"}, env, {});
    ::unsetenv("WS_R13_PARENT_ONLY");
    if (old_path == nullptr) {
        ::unsetenv("PATH");
    } else {
        ::setenv("PATH", saved.c_str(), 1);
    }
    ASSERT_EQ(ran.code, 0) << ran.err << ran.out;
    std::ifstream sid_in(sid_path);
    long sid = -1;
    sid_in >> sid;
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    EXPECT_GT(sid, 0);
    EXPECT_NE(sid, self);
    EXPECT_EQ(ws::test::read_file(cwd_path), "/\n");
    const std::string seen = ws::test::read_file(env_path);
    EXPECT_NE(seen.find("WS_R13_MARKER=present"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("WS_R13_PARENT_ONLY"), std::string::npos) << seen;
}

// The objects lock owns one descriptor until it is destroyed. Returning it
// from lock_objects must move, not copy: a copy would close the lock fd when
// the temporary dies (dropping the flock while the owner still runs), and the
// surviving copy's destructor would close the same fd number a second time,
// hitting whatever another thread has since opened there (the audit helper's
// stdout pipe, measured in
// AgentServer.DeliveryToWaitingFolderKicksTheFolderPassMatchesGo).
TEST(FolderRepo, ObjectsLockIsMoveOnlyAndHeldUntilDestroyed) {
    static_assert(!std::is_copy_constructible_v<ws::ObjectsLock>);
    static_assert(!std::is_copy_assignable_v<ws::ObjectsLock>);
    static_assert(std::is_move_constructible_v<ws::ObjectsLock>);
    ws::test::TempDir dir;
    const std::string repo = dir("objects");
    {
        auto held = ws::lock_objects(repo);
        ASSERT_TRUE(held) << held.error().to_string();
        EXPECT_GE(::fcntl(held->fd, F_GETFD), 0) << "the lock fd was closed before the lock was released";
        const int probe = ::open((repo + ".objects-lock").c_str(), O_RDWR | O_CLOEXEC);
        ASSERT_GE(probe, 0);
        EXPECT_EQ(::flock(probe, LOCK_EX | LOCK_NB), -1) << "the objects lock is not held while its owner lives";
        EXPECT_EQ(errno, EWOULDBLOCK);
        ::close(probe);
    }
    // Destroying the owner releases the flock: a fresh lock succeeds.
    auto again = ws::lock_objects(repo);
    ASSERT_TRUE(again) << again.error().to_string();
    ws::ObjectsLock moved = std::move(*again);
    EXPECT_GE(::fcntl(moved.fd, F_GETFD), 0);
}
