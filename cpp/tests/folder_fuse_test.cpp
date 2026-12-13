// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder FUSE supervisor. The argv cases compare against Go's
// folderMountOptionsWith output, captured into tests/goldens. The lockfile
// cases need no mount. The lifecycle case mounts the prebuilt fork under
// ~/scratch and stops the pid it started.

#include "core/folder_fuse.hpp"

#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

// Both come from CMake: the pinned fork build and this build tree's work dir.
const char *kFuseBin = WS_FUSE_BIN;
const char *kScratch = WS_FOLDER_FUSE_WORK;
const char *kLifeLog = WS_FOLDER_FUSE_WORK "/lifecycle.log";

std::string slurp(const std::string &path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void note(const std::string &line) {
    std::cout << line << "\n";
    std::ofstream out(kLifeLog, std::ios::app);
    out << line << "\n";
}

std::string command_text(const std::vector<std::string> &argv) {
    auto ran = ws::spawn_scrubbed(argv);
    if (!ran) {
        return "spawn failed: " + ran.error().to_string();
    }
    return "exit=" + std::to_string(ran->exit_code) + " out=[" + ran->out + "] err=[" + ran->err + "]";
}

struct Case {
    ws::FolderMountRequest request;
    std::string options;
};

std::vector<Case> load_goldens() {
    std::ifstream in(std::string(WS_GOLDENS) + "/folder_mount_options.txt");
    EXPECT_TRUE(in) << WS_GOLDENS;
    std::vector<Case> cases;
    Case current;
    std::string line;
    auto push = [&] {
        if (!current.request.id.empty()) {
            cases.push_back(current);
            current = Case{};
        }
    };
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line == "---") {
            push();
            continue;
        }
        const auto eq = line.find('=');
        EXPECT_NE(eq, std::string::npos) << line;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "id") {
            current.request.id = value;
        } else if (key == "store") {
            current.request.store = value;
        } else if (key == "lower") {
            current.request.lowers.push_back(value);
        } else if (key == "mount") {
            current.request.mountpoint = value;
        } else if (key == "uid") {
            current.request.owner_uid = std::stoi(value);
        } else if (key == "gid") {
            current.request.owner_gid = std::stoi(value);
        } else if (key == "trash_max") {
            current.request.trash_max_bytes = std::stoull(value);
        } else if (key == "max_upper") {
            current.request.max_upper_bytes = std::stoull(value);
        } else if (key == "build") {
            current.request.build_dirs.push_back(value);
        } else if (key == "git_repo") {
            current.request.git_repo = value;
        } else if (key == "options") {
            current.options = value;
        } else {
            ADD_FAILURE() << "unknown golden key " << key;
        }
    }
    push();
    return cases;
}

TEST(FolderFuse, ArgvMatchesGo) {
    const std::vector<Case> cases = load_goldens();
    ASSERT_EQ(cases.size(), 3u);
    const std::string binary = "/opt/bin/fuse-overlayfs";
    for (const Case &c : cases) {
        EXPECT_EQ(ws::folder_mount_options(c.request), c.options) << c.request.id;
        const std::vector<std::string> argv = ws::folder_mount_argv(binary, c.request);
        ASSERT_EQ(argv.size(), 4u) << c.request.id;
        EXPECT_EQ(argv[0], binary);
        EXPECT_EQ(argv[1], "-o");
        EXPECT_EQ(argv[2], c.options);
        EXPECT_EQ(argv[3], c.request.mountpoint);
    }
}

// A child holds the lock until the parent writes one byte. The parent probes
// while the lock is held, then releases the child and probes again.
pid_t lock_child(const std::string &path, int how, int pipe_read) {
    const pid_t pid = ::fork();
    EXPECT_GE(pid, 0);
    if (pid != 0) {
        return pid;
    }
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        ::_exit(2);
    }
    if (how == LOCK_EX) {
        if (::flock(fd, LOCK_EX) != 0) {
            ::_exit(3);
        }
    } else {
        struct flock lock {};
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        if (::fcntl(fd, F_OFD_SETLK, &lock) != 0) {
            ::_exit(4);
        }
    }
    char byte = 0;
    if (::read(pipe_read, &byte, 1) != 1) {
        ::_exit(5);
    }
    ::_exit(0);
}

TEST(FolderFuse, LockfilePairWithoutAMount) {
    const std::string dir = std::string(kScratch) + "/lock-" + std::to_string(::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string lock = dir + "/lock";
    const std::string mount = dir + "/mnt";
    std::filesystem::create_directory(mount);

    auto absent = ws::folder_mount_health(lock, mount);
    ASSERT_TRUE(absent) << absent.error().to_string();
    EXPECT_TRUE(absent->dead_daemon);
    EXPECT_FALSE(absent->stale_mount);
    EXPECT_FALSE(absent->locks.alive_file);

    int pipes[2] = {-1, -1};
    ASSERT_EQ(::pipe(pipes), 0);
    const pid_t holder = lock_child(lock + ".alive", LOCK_EX, pipes[0]);
    ASSERT_GT(holder, 0);
    // The child must take the lock before the probe. It exits 3 if flock fails;
    // a short poll of /proc/locks is replaced by probing until held or the
    // child has died.
    ws::FolderMountHealth held;
    bool saw = false;
    for (int i = 0; i < 50; ++i) {
        int status = 0;
        const pid_t done = ::waitpid(holder, &status, WNOHANG);
        if (done == holder) {
            FAIL() << "lock child exited before the probe, status " << status;
            break;
        }
        auto view = ws::folder_mount_health(lock, mount);
        ASSERT_TRUE(view) << view.error().to_string();
        if (view->locks.alive_held) {
            held = *view;
            saw = true;
            break;
        }
        ::usleep(20000);
    }
    EXPECT_TRUE(saw);
    EXPECT_FALSE(held.dead_daemon);
    EXPECT_FALSE(held.stale_mount);
    // The probe must not have kept the shared lock: the child still holds
    // LOCK_EX, which a second shared holder would not block, but a probe that
    // took LOCK_EX would have failed the child's flock. The child is still
    // running, so the probe used LOCK_SH and released it.
    char go = 1;
    EXPECT_EQ(::write(pipes[1], &go, 1), 1);
    int status = 0;
    EXPECT_EQ(::waitpid(holder, &status, 0), holder);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    auto free_now = ws::folder_mount_health(lock, mount);
    ASSERT_TRUE(free_now) << free_now.error().to_string();
    EXPECT_TRUE(free_now->dead_daemon);
    EXPECT_TRUE(free_now->locks.alive_file);
    EXPECT_FALSE(free_now->locks.alive_held);

    const pid_t busy = lock_child(lock + ".busy", F_WRLCK, pipes[0]);
    ASSERT_GT(busy, 0);
    bool saw_busy = false;
    for (int i = 0; i < 50; ++i) {
        auto view = ws::folder_mount_health(lock, mount);
        ASSERT_TRUE(view) << view.error().to_string();
        if (view->locks.busy) {
            saw_busy = true;
            break;
        }
        int st = 0;
        if (::waitpid(busy, &st, WNOHANG) == busy) {
            FAIL() << "busy child exited " << st;
            break;
        }
        ::usleep(20000);
    }
    EXPECT_TRUE(saw_busy);
    EXPECT_EQ(::write(pipes[1], &go, 1), 1);
    EXPECT_EQ(::waitpid(busy, &status, 0), busy);
    auto quiet = ws::folder_mount_health(lock, mount);
    ASSERT_TRUE(quiet) << quiet.error().to_string();
    EXPECT_FALSE(quiet->locks.busy);
    ::close(pipes[0]);
    ::close(pipes[1]);
    std::filesystem::remove_all(dir);
}

TEST(FolderFuse, SpawnDropsTestVariablesInRelease) {
    ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "folder-fuse", 1);
    ::setenv("WS_FUSE_KEEP", "yes", 1);
    auto ran = ws::spawn_scrubbed({"/usr/bin/printenv"});
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_KILL_AT");
    ::unsetenv("WS_FUSE_KEEP");
    ASSERT_TRUE(ran) << ran.error().to_string();
    EXPECT_EQ(ran->exit_code, 0) << ran->err;
    EXPECT_NE(ran->out.find("WS_FUSE_KEEP=yes"), std::string::npos) << ran->out;
#if defined(WS_TESTHOOKS)
    EXPECT_NE(ran->out.find("BUILD_SNAPSHOTTER_TEST_KILL_AT=folder-fuse"), std::string::npos) << ran->out;
#else
    EXPECT_EQ(ran->out.find("BUILD_SNAPSHOTTER_TEST_KILL_AT"), std::string::npos) << ran->out;
#endif
}

TEST(FolderFuse, UnknownOptionIsTheForksRefusal) {
    if (!std::filesystem::exists(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin
               << " (build it with deploy/build-fuse-overlayfs.sh, or pass -DWS_FUSE_BIN)";
    }
    auto ran = ws::spawn_scrubbed({kFuseBin, "-o", "not_an_option=1", "/no/such/mount"});
    ASSERT_TRUE(ran) << ran.error().to_string();
    EXPECT_NE(ran->exit_code, 0);
    EXPECT_NE(ran->err.find("unknown option:"), std::string::npos) << ran->err;
}

struct MountGuard {
    std::string root;
    std::optional<ws::SupervisedMount> mounted;
    ~MountGuard() {
        if (mounted) {
            auto stopped = ws::stop_folder_mount(*mounted);
            if (!stopped) {
                note("teardown stop failed: " + stopped.error().to_string());
            }
        }
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

TEST(FolderFuse, LifecycleMount) {
    std::filesystem::create_directories(kScratch);
    if (!std::filesystem::is_regular_file(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin
               << " (build it with deploy/build-fuse-overlayfs.sh, or pass -DWS_FUSE_BIN)";
    }
    MountGuard guard;
    guard.root = std::string(kScratch) + "/mnt-" + std::to_string(::getpid());
    std::filesystem::remove_all(guard.root);
    const std::string lower = guard.root + "/lower";
    const std::string upper = guard.root + "/upper";
    const std::string work = guard.root + "/work";
    const std::string trash = guard.root + "/trash";
    const std::string mnt = guard.root + "/mnt";
    for (const std::string &dir : {lower, upper, work, trash, mnt, guard.root + "/store"}) {
        std::filesystem::create_directories(dir);
    }
    // The store is the parent of upper/work/trash/lock, matching Go's r.Store.
    const std::string store = guard.root + "/store";
    std::filesystem::rename(upper, store + "/upper");
    std::filesystem::rename(work, store + "/work");
    std::filesystem::rename(trash, store + "/trash");
    std::ofstream(lower + "/hello") << "from-lower\n";

    ws::FolderMountRequest request;
    request.id = "w2c";
    request.store = store;
    request.lowers = {lower};
    request.mountpoint = mnt;
    request.owner_uid = static_cast<int>(::getuid());
    request.owner_gid = static_cast<int>(::getgid());
    request.trash_max_bytes = 1048576;
    request.max_upper_bytes = 8388608;

    auto started = ws::start_folder_mount(kFuseBin, request);
    if (!started) {
        const std::string why = started.error().to_string();
        if (why.find("Operation not permitted") != std::string::npos ||
            why.find("Permission denied") != std::string::npos) {
            GTEST_SKIP() << "FUSE mount not permitted for this user: " << why;
        }
        FAIL() << why;
    }
    guard.mounted = *started;
    note("started pid=" + std::to_string(started->pid) + " start=" + std::to_string(started->start_ticks) +
         " mount=" + mnt);

    auto health = ws::folder_mount_health(started->lockfile, mnt);
    ASSERT_TRUE(health) << health.error().to_string();
    EXPECT_FALSE(health->dead_daemon);
    EXPECT_FALSE(health->stale_mount);
    EXPECT_TRUE(health->mount.fuse);
    EXPECT_TRUE(health->locks.alive_held);
    EXPECT_FALSE(health->locks.busy);

    EXPECT_EQ(slurp(mnt + "/hello"), "from-lower\n");
    {
        std::ofstream created(mnt + "/new");
        created << "through-mount\n";
    }
    EXPECT_EQ(slurp(store + "/upper/new"), "through-mount\n");
    struct stat st {};
    ASSERT_EQ(::stat((store + "/upper/new").c_str(), &st), 0);
    EXPECT_EQ(st.st_uid, static_cast<uid_t>(request.owner_uid));
    EXPECT_EQ(st.st_gid, static_cast<gid_t>(request.owner_gid));

    // An open handle makes PATH.busy report in use, and closing it clears it.
    {
        const int fd = ::open((mnt + "/hello").c_str(), O_RDONLY | O_CLOEXEC);
        ASSERT_GE(fd, 0);
        auto busy = ws::folder_mount_health(started->lockfile, mnt);
        ASSERT_TRUE(busy) << busy.error().to_string();
        EXPECT_TRUE(busy->locks.busy);
        ::close(fd);
    }
    // The daemon drops the OFD lock in its release handler, which runs after
    // close returns. Poll until that handler has run; a lock that stays is a
    // failure, not a longer wait.
    bool cleared = false;
    ws::FolderMountHealth quiet;
    for (int i = 0; i < 50; ++i) {
        auto view = ws::folder_mount_health(started->lockfile, mnt);
        ASSERT_TRUE(view) << view.error().to_string();
        quiet = *view;
        if (!quiet.locks.busy) {
            cleared = true;
            note("busy cleared after " + std::to_string(i) + " probes");
            break;
        }
        ::usleep(20000);
    }
    EXPECT_TRUE(cleared) << "PATH.busy stayed locked after the handle was closed";

    auto second = ws::start_folder_mount(kFuseBin, request);
    ASSERT_FALSE(second);
    EXPECT_NE(second.error().to_string().find("held by another process"), std::string::npos)
        << second.error().to_string();
    // The first daemon is still the one we started.
    EXPECT_TRUE(ws::processes_holding(started->lockfile + ".alive") == std::vector<pid_t>{started->pid});

    // A dead daemon leaves a stale mount. SIGKILL is this test's own pid.
    ASSERT_EQ(::kill(started->pid, SIGKILL), 0);
    for (int i = 0; i < 50 && ::access(("/proc/" + std::to_string(started->pid)).c_str(), F_OK) == 0; ++i) {
        ::usleep(20000);
    }
    ASSERT_NE(::access(("/proc/" + std::to_string(started->pid)).c_str(), F_OK), 0);
    auto stale = ws::folder_mount_health(started->lockfile, mnt);
    ASSERT_TRUE(stale) << stale.error().to_string();
    EXPECT_TRUE(stale->dead_daemon);
    EXPECT_TRUE(stale->stale_mount);
    EXPECT_EQ(stale->mount.stat_errno, ENOTCONN);
    EXPECT_TRUE(stale->mount.in_mountinfo);
    note("after SIGKILL " + command_text({"/usr/bin/findmnt", "-n", "-M", mnt, "-o", "TARGET,FSTYPE"}));
    note("after SIGKILL " + command_text({"/usr/bin/ps", "-p", std::to_string(started->pid), "-o", "pid,stat,cmd"}));

    auto stopped = ws::stop_folder_mount(*started);
    ASSERT_TRUE(stopped) << stopped.error().to_string();
    guard.mounted.reset();
    const std::string findmnt = command_text({"/usr/bin/findmnt", "-n", "-M", mnt, "-o", "TARGET,FSTYPE"});
    const std::string ps = command_text({"/usr/bin/ps", "-p", std::to_string(started->pid), "-o", "pid,stat,cmd"});
    note("after stop " + findmnt);
    note("after stop " + ps);
    EXPECT_NE(findmnt.find("exit=1"), std::string::npos) << findmnt;
    EXPECT_NE(ps.find("exit=1"), std::string::npos) << ps;
    auto gone = ws::folder_mount_health(started->lockfile, mnt);
    ASSERT_TRUE(gone) << gone.error().to_string();
    EXPECT_TRUE(gone->dead_daemon);
    EXPECT_FALSE(gone->stale_mount);
    EXPECT_FALSE(gone->mount.in_mountinfo);
}

// folderMount empties the workdir after folderDirs and before the exec
// (folder.go:1987-1992): an older fork left work/N after removing a non-empty
// directory and a later mount could then fail (design D4). The workdir "holds
// nothing between mounts" (folder.go:1888-1890). Two halves, cheapest first.
//
// Ordering: the spawn target is a path that does not exist, so the exec fails
// with 127 after everything start_folder_mount did before it. The planted
// entries are gone and work/ itself survives: the emptying ran, and no daemon
// was ever started, so it ran before the spawn.
TEST(FolderFuse, StartEmptiesTheWorkdirBeforeTheSpawn) {
    const std::string dir = std::string(kScratch) + "/empty-" + std::to_string(::getpid());
    std::filesystem::remove_all(dir);
    const std::string store = dir + "/store";
    const std::string work = store + "/work";
    std::filesystem::create_directories(work + "/3/nested");
    std::ofstream(work + "/573") << "file above N\n";
    std::ofstream(work + "/3/nested/leaf") << "old workdir entry\n";

    ws::FolderMountRequest request;
    request.id = "w2c-empty";
    request.store = store;
    request.mountpoint = dir + "/no-such-mount";
    request.owner_uid = static_cast<int>(::getuid());
    request.owner_gid = static_cast<int>(::getgid());

    const std::string missing = dir + "/no-such-binary";
    auto started = ws::start_folder_mount(missing, request);
    ASSERT_FALSE(started) << "a missing binary must not produce a supervised mount";
    const std::string why = started.error().to_string();
    EXPECT_NE(why.find("execve " + missing + " failed"), std::string::npos) << why;
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::is_directory(work, ec)) << "the workdir itself must survive emptying";
    const auto left = std::filesystem::directory_iterator(work, ec);
    EXPECT_FALSE(ec) << ec.message();
    EXPECT_TRUE(left == std::filesystem::directory_iterator()) << "work/ still holds an entry after start";
    std::filesystem::remove_all(dir);

    // The mount half: a store with the same plant and a real fork. The daemon
    // has to come up, and the entry could not have survived into a workdir the
    // daemon accepted (the fork builds its own work/N below it).
    std::filesystem::create_directories(kScratch);
    if (!std::filesystem::is_regular_file(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin
               << " (build it with deploy/build-fuse-overlayfs.sh, or pass -DWS_FUSE_BIN)";
    }
    MountGuard guard;
    guard.root = std::string(kScratch) + "/empty-mnt-" + std::to_string(::getpid());
    std::filesystem::remove_all(guard.root);
    const std::string lower = guard.root + "/lower";
    const std::string mnt = guard.root + "/mnt";
    const std::string store2 = guard.root + "/store";
    for (const std::string &d : {lower, mnt, store2 + "/upper", store2 + "/work", store2 + "/trash"}) {
        std::filesystem::create_directories(d);
    }
    std::filesystem::create_directories(store2 + "/work/2/nested");
    std::ofstream(store2 + "/work/573") << "file above N\n";
    std::ofstream(lower + "/hello") << "from-lower\n";

    ws::FolderMountRequest mount_request = request;
    mount_request.store = store2;
    mount_request.lowers = {lower};
    mount_request.mountpoint = mnt;
    mount_request.trash_max_bytes = 1048576;
    mount_request.max_upper_bytes = 8388608;
    auto mounted = ws::start_folder_mount(kFuseBin, mount_request);
    if (!mounted) {
        const std::string text = mounted.error().to_string();
        if (text.find("Operation not permitted") != std::string::npos ||
            text.find("Permission denied") != std::string::npos) {
            GTEST_SKIP() << "FUSE mount not permitted for this user: " << text;
        }
        FAIL() << text;
    }
    guard.mounted = *mounted;
    // The plant is gone while the daemon serves the mount: the daemon read the
    // workdir as empty, and the entry could not have survived into it.
    EXPECT_FALSE(std::filesystem::exists(store2 + "/work/573"));
    EXPECT_FALSE(std::filesystem::exists(store2 + "/work/2"));
    std::filesystem::create_directory(mnt + "/dir-after-mount");
    EXPECT_TRUE(std::filesystem::is_directory(store2 + "/upper/dir-after-mount"));
    auto stopped = ws::stop_folder_mount(*mounted);
    ASSERT_TRUE(stopped) << stopped.error().to_string();
    guard.mounted.reset();
}

// filepath.Join(filepath.Dir(filepath.Dir(repo)), "shadows", ID+".git")
// (folder_shadow.go:100). filepath.Dir splits at the LAST separator and cleans
// only the part before it (internal/filepathlite/path.go), so a trailing slash
// is the separator that ends the last element and removes just that element:
// with "/private/proj/folders/x.git/" the first Dir is the repo itself and two
// Dirs leave "/private/proj/folders", so the shadow is
// "/private/proj/folders/shadows/x.git"; without the slash two Dirs leave
// "/private/proj". Measured against go1.27; the no-slash case is the control.
TEST(FolderFuse, TrailingSlashRepoDerivesGoShadowPath) {
    ws::FolderMountRequest request;
    request.id = "x";
    request.store = "/var/lib/ws/store/x";
    request.lowers = {"/layers/x"};
    request.mountpoint = "/run/ws-folders/x/tree";
    request.git_repo = "/private/proj/folders/x.git/";
    const std::string opts = ws::folder_mount_options(request);
    EXPECT_NE(opts.find(",git_dir=/private/proj/folders/shadows/x.git,"), std::string::npos) << opts;
    EXPECT_NE(opts.find(",git_refs=refs/overlayfs-pipeline/head/x"), std::string::npos) << opts;
    const std::vector<std::string> argv = ws::folder_mount_argv("/opt/bin/fuse-overlayfs", request);
    ASSERT_EQ(argv.size(), 4u);
    EXPECT_EQ(argv[2], opts);

    request.git_repo = "/private/proj/folders/x.git";
    EXPECT_NE(ws::folder_mount_options(request).find(",git_dir=/private/proj/shadows/x.git,"), std::string::npos)
        << ws::folder_mount_options(request);

    // Last separator at index 0: Go's Dir("/x.git") is "/", so the shadow is
    // "/shadows/x.git", absolute (measured against go1.27 filepath.Dir).
    request.git_repo = "/x.git";
    EXPECT_NE(ws::folder_mount_options(request).find(",git_dir=/shadows/x.git,"), std::string::npos)
        << ws::folder_mount_options(request);
}

// R13: start_folder_mount's spawn_scrubbed starts the binary in its own session.
// The binary here records that session, then execs the real fork. /proc/<daemon
// pid>/stat field 6 is the daemon's session; the fork's daemonize also calls
// setsid, so that field differs even without our setsid. The recorded session
// is the one spawn_scrubbed created, and it is what fails if that call goes
// back to a fork without setsid.
TEST(FolderFuse, MountDaemonLeadsItsOwnSession) {
    std::filesystem::create_directories(kScratch);
    if (!std::filesystem::is_regular_file(kFuseBin)) {
        FAIL() << "pinned fork binary missing at " << kFuseBin;
    }
    MountGuard guard;
    guard.root = std::string(kScratch) + "/session-" + std::to_string(::getpid());
    std::filesystem::remove_all(guard.root);
    const std::string lower = guard.root + "/lower";
    const std::string mnt = guard.root + "/mnt";
    const std::string store = guard.root + "/store";
    const std::string sid_path = guard.root + "/sid";
    for (const std::string &d : {lower, mnt, store + "/upper", store + "/work", store + "/trash"}) {
        std::filesystem::create_directories(d);
    }
    std::ofstream(lower + "/hello") << "from-lower\n";
    const std::string shim = guard.root + "/shim";
    {
        std::ofstream out(shim);
        out << "#!/usr/bin/python3\n"
            << "import os, sys\n"
            << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n"
            << "os.execv('" << kFuseBin << "', ['" << kFuseBin << "'] + sys.argv[1:])\n";
    }
    ASSERT_EQ(::chmod(shim.c_str(), 0755), 0);

    ws::FolderMountRequest request;
    request.id = "r13-session";
    request.store = store;
    request.lowers = {lower};
    request.mountpoint = mnt;
    request.owner_uid = static_cast<int>(::getuid());
    request.owner_gid = static_cast<int>(::getgid());
    request.trash_max_bytes = 1048576;
    request.max_upper_bytes = 8388608;
    auto started = ws::start_folder_mount(shim, request);
    if (!started) {
        const std::string text = started.error().to_string();
        if (text.find("Operation not permitted") != std::string::npos ||
            text.find("Permission denied") != std::string::npos) {
            GTEST_SKIP() << "FUSE mount not permitted for this user: " << text;
        }
        FAIL() << text;
    }
    guard.mounted = *started;
    const long self = ws::test::proc_sid(::getpid());
    const long daemon = ws::test::proc_sid(started->pid);
    ASSERT_GT(self, 0);
    ASSERT_GT(daemon, 0) << "daemon pid " << started->pid;
    EXPECT_NE(daemon, self);
    std::ifstream sid_in(sid_path);
    long spawned = -1;
    sid_in >> spawned;
    EXPECT_GT(spawned, 0) << "spawn_scrubbed's child did not record its session";
    EXPECT_NE(spawned, self);
    auto stopped = ws::stop_folder_mount(*started);
    ASSERT_TRUE(stopped) << stopped.error().to_string();
    guard.mounted.reset();
}

} // namespace
