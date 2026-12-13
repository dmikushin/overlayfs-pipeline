// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/git_source_test.go and of the spool/quarantine
// cases in r4none_test.go (TestSweepIncomingAfterKilledSpool,
// TestSweepQuarantinesAfterKilledReceive). Repositories live under the
// test's TempDir, never a path the test did not create.

#include "core/git_source.hpp"
#include "core/killpoint.hpp"
#include "core/modules.hpp"
#include "core/sysx.hpp"
#include "support.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "sys/process.hpp"
#include "sys/stdfs.hpp"

namespace {

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

std::string git(const std::vector<std::string> &args, std::string_view input = {}) {
    const auto ran = ws::git_capture(args, input);
    EXPECT_EQ(ran.code, 0) << "git " << args[0] << " stderr: " << ran.err << " stdout: " << ran.out;
    return trim(ran.out);
}

std::string published_of(const std::string &repo) {
    auto text = ovl::sys::stdfs::read_to_string(repo + "/refs/heads/published");
    EXPECT_TRUE(text.has_value()) << repo;
    if (!text) {
        return {};
    }
    return trim(*text);
}

void age(const std::string &path) {
    const auto when = std::filesystem::file_time_type::clock::now() - std::chrono::hours(2);
    std::filesystem::last_write_time(path, when);
}

// archive/tar as Go writes one PAX file (typeflag x, then typeflag 0).
// Checksum is the unsigned sum with the checksum field counted as spaces.
std::string tar_checksum(std::string header) {
    for (int i = 0; i < 8; ++i) {
        header[148 + i] = ' ';
    }
    unsigned sum = 0;
    for (unsigned char c : header) {
        sum += c;
    }
    char field[8];
    std::snprintf(field, sizeof(field), "%06o", sum);
    header.replace(148, 6, field);
    header[154] = '\0';
    header[155] = ' ';
    return header;
}

void put_octal(std::string &header, std::size_t at, std::size_t width, unsigned long value) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*lo", static_cast<int>(width - 1), value);
    std::memcpy(header.data() + at, buf, width - 1);
    header[at + width - 1] = '\0';
}

std::string module_tar(const std::string &commit, const std::string &pack) {
    const std::string record_body = [&] {
        const std::string key = "OVERLAY.commit";
        int len = 0;
        for (;;) {
            const std::string digits = std::to_string(len);
            const int next = static_cast<int>(digits.size() + 1 + key.size() + 1 + commit.size() + 1);
            if (next == len) {
                return digits + " " + key + "=" + commit + "\n";
            }
            len = next;
        }
    }();
    auto header = [](const std::string &name, unsigned mode, unsigned long size, char typeflag) {
        std::string h(512, '\0');
        std::memcpy(h.data(), name.data(), name.size());
        put_octal(h, 100, 8, mode);
        put_octal(h, 108, 8, 0);
        put_octal(h, 116, 8, 0);
        put_octal(h, 124, 12, size);
        put_octal(h, 136, 12, 0);
        h[156] = typeflag;
        std::memcpy(h.data() + 257, "ustar\0", 6);
        std::memcpy(h.data() + 263, "00", 2);
        // archive/tar writes devmajor and devminor as octal zero, not NUL.
        // Measured against Go's tar.Writer on this host: without them the
        // checksum differs and a byte compare with the client stream fails.
        put_octal(h, 329, 8, 0);
        put_octal(h, 337, 8, 0);
        return tar_checksum(h);
    };
    std::string out = header("PaxHeaders.0/module.pack", 0, record_body.size(), 'x');
    out += record_body;
    out.append((512 - (record_body.size() % 512)) % 512, '\0');
    out += header("module.pack", 0600, pack.size(), '0');
    out += pack;
    out.append((512 - (pack.size() % 512)) % 512, '\0');
    out.append(1024, '\0');
    return out;
}

struct EnvGuard {
    std::string name;
    bool had = false;
    std::string old;
    EnvGuard(const char *n, const std::string &value) : name(n) {
        if (const char *cur = std::getenv(n)) {
            had = true;
            old = cur;
        }
        ::setenv(n, value.c_str(), 1);
    }
    ~EnvGuard() {
        if (had) {
            ::setenv(name.c_str(), old.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

struct Fixture {
    ws::test::TempDir dir;
    EnvGuard tmpdir;
    std::string src;
    std::string module;
    std::string tip;
    ws::GitSourceProject project;

    Fixture() : tmpdir("TMPDIR", dir.path()) {
        src = dir("src");
        std::filesystem::create_directories(src);
        std::filesystem::create_directories(dir("projects"));
        std::filesystem::create_directories(dir("state"));
        ws::git_argv_record(false);
        git({"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "init", "-q"});
        git({"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
             "base", "--allow-empty"});
        module = git({"-C", src, "rev-parse", "HEAD"});
        project.name = "fixture";
        project.projects = dir("projects");
        project.state = dir("state");
        project.repo = project.projects + "/fixture.git";
        project.path = dir("checkout");
        project.lock_wait = std::chrono::seconds(5);
        project.lock_timeout = std::chrono::seconds(5);
    }

    std::string pack_of(const std::string &oid) const {
        const auto ran = ws::git_capture({"pack-objects", "--stdout", "-q", "--revs"}, oid + "\n",
                                          {{"GIT_DIR", src + "/.git"},
                                           {"GIT_CONFIG_GLOBAL", "/dev/null"},
                                           {"GIT_CONFIG_SYSTEM", "/dev/null"}});
        EXPECT_EQ(ran.code, 0) << ran.err;
        return ran.out;
    }
};

const char *import_root() { return std::getenv("WS_GIT_IMPORT_ROOT"); }

} // namespace

TEST(GitSource, DoesNotPublishBeforeSubmodulesAreAvailable) {
    if (import_root() != nullptr) {
        ws::GitSourceProject project;
        const std::string root = import_root();
        project.name = "fixture";
        project.projects = root + "/projects";
        project.state = root + "/state";
        project.repo = project.projects + "/fixture.git";
        project.path = root + "/checkout";
        const std::string objects = ws::test::read_file(std::getenv("WS_GIT_IMPORT_OBJECTS"));
        const std::string modules = ws::test::read_file(std::getenv("WS_GIT_IMPORT_MODULES"));
        auto advanced = ws::fast_forward_git_source(project, objects, &modules, std::getenv("WS_GIT_IMPORT_TIP"));
        if (!advanced) {
            std::_Exit(2);
        }
        std::_Exit(0);
    }

    Fixture fx;
    const std::string old_pack = fx.pack_of(fx.module);
    ws::GitSourceProject bare = fx.project;
    bare.path.clear();
    auto created = ws::create_git_source_repository(bare, old_pack, nullptr, fx.module);
    ASSERT_TRUE(created.has_value()) << created.error().to_string();

    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    const std::string tip_pack = fx.pack_of(fx.tip);

    auto refused = ws::fast_forward_git_source(fx.project, tip_pack, nullptr, fx.tip);
    ASSERT_FALSE(refused.has_value());
    EXPECT_NE(refused.error().to_string().find("submodule module"), std::string::npos) << refused.error().to_string();
    EXPECT_EQ(published_of(fx.project.repo), fx.module);

    if (!ws::testhooks_built()) {
        return;
    }
    const std::string modules = module_tar(fx.module, fx.pack_of(fx.module));
    const std::string objects_path = fx.dir("objects.pack");
    const std::string modules_path = fx.dir("modules.tar");
    ASSERT_TRUE(ovl::sys::stdfs::write(objects_path, tip_pack).has_value());
    ASSERT_TRUE(ovl::sys::stdfs::write(modules_path, modules).has_value());
    const std::string once = fx.dir("once");
    std::filesystem::create_directory(once);

    ws::test::Exec child(WS_SELF, {"--gtest_filter=GitSource.DoesNotPublishBeforeSubmodulesAreAvailable"},
                         {{"WS_GIT_IMPORT_ROOT", fx.dir.path()},
                          {"WS_GIT_IMPORT_OBJECTS", objects_path},
                          {"WS_GIT_IMPORT_MODULES", modules_path},
                          {"WS_GIT_IMPORT_TIP", fx.tip},
                          {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "modules-ref-created"},
                          {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once}});
    EXPECT_EQ(child.wait(), -SIGKILL);
    EXPECT_TRUE(std::filesystem::exists(once + "/modules-ref-created.killed"));
    EXPECT_EQ(published_of(fx.project.repo), fx.module);

    auto advanced = ws::fast_forward_git_source(fx.project, tip_pack, &modules, fx.tip);
    ASSERT_TRUE(advanced.has_value()) << advanced.error().to_string();
    EXPECT_TRUE(*advanced);
    EXPECT_EQ(published_of(fx.project.repo), fx.tip);
    auto checked = ws::check_modules(fx.project, fx.project.repo, fx.tip, "");
    EXPECT_TRUE(checked.has_value()) << checked.error().to_string();
}

TEST(GitSource, FreshRefusesMissingSubmoduleWithoutPublishing) {
    Fixture fx;
    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    auto created = ws::create_git_source_repository(fx.project, fx.pack_of(fx.tip), nullptr, fx.tip);
    ASSERT_FALSE(created.has_value());
    EXPECT_NE(created.error().to_string().find("submodule module"), std::string::npos) << created.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(fx.project.repo));
}

TEST(GitSource, FreshPublishesWithCompleteSubmoduleMirrors) {
    Fixture fx;
    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    const std::string modules = module_tar(fx.module, fx.pack_of(fx.module));
    auto created = ws::create_git_source_repository(fx.project, fx.pack_of(fx.tip), &modules, fx.tip);
    ASSERT_TRUE(created.has_value()) << created.error().to_string();
    EXPECT_EQ(published_of(fx.project.repo), fx.tip);
    auto checked = ws::check_modules(fx.project, fx.project.repo, fx.tip, "");
    EXPECT_TRUE(checked.has_value()) << checked.error().to_string();
}

TEST(GitSource, SameTipRepairsSubmoduleMirrorsWithoutAdvancing) {
    Fixture fx;
    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    const std::string pack = fx.pack_of(fx.tip);
    ws::GitSourceProject bare = fx.project;
    bare.path.clear();
    auto seeded = ws::create_git_source_repository(bare, pack, nullptr, fx.tip);
    ASSERT_TRUE(seeded.has_value()) << seeded.error().to_string();

    auto refused = ws::fast_forward_git_source(fx.project, pack, nullptr, fx.tip);
    ASSERT_FALSE(refused.has_value());
    EXPECT_NE(refused.error().to_string().find("submodule module"), std::string::npos) << refused.error().to_string();

    const std::string modules = module_tar(fx.module, fx.pack_of(fx.module));
    auto repaired = ws::fast_forward_git_source(fx.project, pack, &modules, fx.tip);
    ASSERT_TRUE(repaired.has_value()) << repaired.error().to_string();
    EXPECT_FALSE(*repaired);
    EXPECT_EQ(published_of(fx.project.repo), fx.tip);
    auto checked = ws::check_modules(fx.project, fx.project.repo, fx.tip, "");
    EXPECT_TRUE(checked.has_value()) << checked.error().to_string();
}

TEST(GitSource, ArgvEqualsGoOnFreshPublish) {
    Fixture fx;
    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    const std::string modules = module_tar(fx.module, fx.pack_of(fx.module));
    const std::string objects = fx.pack_of(fx.tip);
    const std::string staging = fx.project.repo + ".new";
    const std::string mirror = fx.project.projects + "/fixture.modules/module.git";
    const std::string fsync(ws::kGitFsync);
    const std::string pref(ws::kPublishedRef);
    const std::vector<std::vector<std::string>> want = {
        {"git", "init", "-q", "--bare", staging},
        {"git", "-C", staging, "config", "core.sharedRepository", "0640"},
        {"git", "-C", staging, "config", "core.fsync", fsync},
        {"git", "-C", staging, "symbolic-ref", "HEAD", pref},
        {"git", "-C", staging, "index-pack", "--stdin", "--fix-thin", "--strict"},
        {"git", "init", "-q", "--bare", mirror},
        {"git", "-C", mirror, "config", "core.sharedRepository", "0640"},
        {"git", "-C", mirror, "config", "core.fsync", fsync},
        {"git", "-C", mirror, "config", "uploadpack.allowAnySHA1InWant", "true"},
        {"git", "-C", mirror, "index-pack", "--stdin", "--fix-thin", "--strict"},
        {"git", "-C", mirror, "update-ref", "refs/pipeline/" + fx.module, fx.module},
        {"git", "-C", staging, "ls-tree", "-r", "-z", fx.tip},
        {"git", "-C", staging, "config", "--blob", fx.tip + ":.gitmodules", "--get-regexp",
         R"(^submodule\..*\.path$)"},
        {"git", "-C", mirror, "cat-file", "-e", fx.module + "^{commit}"},
        {"git", "-C", mirror, "ls-tree", "-r", "-z", fx.module},
        {"git", "-C", mirror, "config", "--blob", fx.module + ":.gitmodules", "--get-regexp",
         R"(^submodule\..*\.path$)"},
        {"git", "-C", staging, "update-ref", pref, fx.tip, ""},
    };
    ws::git_argv_clear();
    ws::git_argv_record(true);
    auto created = ws::create_git_source_repository(fx.project, objects, &modules, fx.tip);
    ws::git_argv_record(false);
    ASSERT_TRUE(created.has_value()) << created.error().to_string();
    const auto got = ws::git_argv_log();
    ASSERT_EQ(got.size(), want.size()) << "argv count";
    for (std::size_t i = 0; i < want.size(); ++i) {
        EXPECT_EQ(got[i].argv, want[i]) << "argv index " << i;
    }
    ASSERT_GE(got.size(), 5u);
    EXPECT_EQ(got[4].env.size(), 2u);
    EXPECT_EQ(got[4].env[0].first, "GIT_OBJECT_DIRECTORY");
    EXPECT_EQ(got[4].env[1].first, "GIT_ALTERNATE_OBJECT_DIRECTORIES");
    EXPECT_NE(got[4].env[0].second.find("/incoming-"), std::string::npos);
}

TEST(GitSource, SweepIncomingAfterKilledSpool) {
    ws::test::TempDir dir;
    const std::string projects = dir("projects");
    std::filesystem::create_directories(projects + "/.incoming");
    const std::string left = projects + "/.incoming/objects-123456";
    ASSERT_TRUE(ovl::sys::stdfs::write(left, "x").has_value());
    age(left);
    const std::string fresh = projects + "/.incoming/modules-654321";
    ASSERT_TRUE(ovl::sys::stdfs::write(fresh, "").has_value());
    for (int i = 0; i < 2; ++i) {
        ws::sweep_incoming(projects);
        EXPECT_FALSE(std::filesystem::exists(left)) << "pass " << i;
        EXPECT_TRUE(std::filesystem::exists(fresh)) << "pass " << i;
    }
}

TEST(GitSource, SweepQuarantinesAfterKilledReceive) {
    ws::test::TempDir dir;
    const std::string projects = dir("projects");
    const std::string dead = projects + "/p.git/objects/incoming-AAAA/pack/tmp_pack_1";
    std::filesystem::create_directories(std::filesystem::path(dead).parent_path());
    ASSERT_TRUE(ovl::sys::stdfs::write(dead, "x").has_value());
    age(dead);
    age(projects + "/p.git/objects/incoming-AAAA/pack");
    age(projects + "/p.git/objects/incoming-AAAA");
    const std::string live = projects + "/p.modules/sub.git/objects/incoming-BBBB/pack";
    std::filesystem::create_directories(live);
    const std::string orphan = projects + "/p.modules/sub.git/objects/pack/pack-1.pack";
    std::filesystem::create_directories(std::filesystem::path(orphan).parent_path());
    ASSERT_TRUE(ovl::sys::stdfs::write(orphan, "x").has_value());
    age(orphan);
    const std::string rev = projects + "/p.modules/sub.git/objects/pack/pack-1.rev";
    ASSERT_TRUE(ovl::sys::stdfs::write(rev, "x").has_value());
    age(rev);
    const std::string indexed = projects + "/p.git/objects/pack/pack-2.pack";
    std::filesystem::create_directories(std::filesystem::path(indexed).parent_path());
    ASSERT_TRUE(ovl::sys::stdfs::write(indexed, "x").has_value());
    age(indexed);
    const std::string idx = projects + "/p.git/objects/pack/pack-2.idx";
    ASSERT_TRUE(ovl::sys::stdfs::write(idx, "x").has_value());
    age(idx);
    for (int i = 0; i < 2; ++i) {
        ws::sweep_quarantines(projects);
        EXPECT_FALSE(std::filesystem::exists(projects + "/p.git/objects/incoming-AAAA")) << i;
        EXPECT_FALSE(std::filesystem::exists(orphan)) << i;
        EXPECT_FALSE(std::filesystem::exists(rev)) << i;
        EXPECT_TRUE(std::filesystem::exists(live)) << i;
        EXPECT_TRUE(std::filesystem::exists(indexed)) << i;
    }
}

// The client is Go's archive/tar, not this file's writer. This test builds the
// stream with archive/tar and imports it, so a reader that only accepts the
// C++ writer fails here.
TEST(GitSource, ReadsGoArchiveTar) {
    Fixture fx;
    git({"-C", fx.src, "update-index", "--add", "--cacheinfo", "160000," + fx.module + ",module"});
    git({"-C", fx.src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm",
         "add submodule"});
    fx.tip = git({"-C", fx.src, "rev-parse", "HEAD"});
    const std::string pack = fx.pack_of(fx.module);
    const std::string pack_path = fx.dir("module.pack");
    ASSERT_TRUE(ovl::sys::stdfs::write(pack_path, pack).has_value());
    const std::string go_src = fx.dir("tar.go");
    const std::string go_tar = fx.dir("go.tar");
    const std::string program =
        "package main\n"
        "import (\"archive/tar\"; \"os\")\n"
        "func main() {\n"
        "  body, err := os.ReadFile(os.Args[1])\n"
        "  if err != nil { panic(err) }\n"
        "  f, err := os.Create(os.Args[3])\n"
        "  if err != nil { panic(err) }\n"
        "  tw := tar.NewWriter(f)\n"
        "  if err = tw.WriteHeader(&tar.Header{Name: \"module.pack\", Mode: 0600, Size: int64(len(body)), "
        "PAXRecords: map[string]string{\"OVERLAY.commit\": os.Args[2]}}); err != nil { panic(err) }\n"
        "  if _, err = tw.Write(body); err != nil { panic(err) }\n"
        "  if err = tw.Close(); err != nil { panic(err) }\n"
        "  if err = f.Close(); err != nil { panic(err) }\n"
        "}\n";
    ASSERT_TRUE(ovl::sys::stdfs::write(go_src, program).has_value());
    ws::test::Exec go("/usr/bin/go", {"run", go_src, pack_path, fx.module, go_tar});
    ASSERT_EQ(go.wait(), 0);
    const std::string modules = ws::test::read_file(go_tar);
    ASSERT_FALSE(modules.empty());
    auto created = ws::create_git_source_repository(fx.project, fx.pack_of(fx.tip), &modules, fx.tip);
    ASSERT_TRUE(created.has_value()) << created.error().to_string();
    EXPECT_EQ(published_of(fx.project.repo), fx.tip);
    auto checked = ws::check_modules(fx.project, fx.project.repo, fx.tip, "");
    EXPECT_TRUE(checked.has_value()) << checked.error().to_string();
}

TEST(GitSource, SpoolUnlinksTheName) {
    ws::test::TempDir dir;
    const std::string projects = dir("projects");
    int fds[2] = {-1, -1};
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], "pack-bytes", 10), 10);
    ::close(fds[1]);
    auto got = ws::spool(projects, fds[0], "objects", std::chrono::seconds(2));
    ::close(fds[0]);
    ASSERT_TRUE(got.has_value()) << got.error().to_string();
    EXPECT_EQ(*got, "pack-bytes");
    EXPECT_TRUE(std::filesystem::is_empty(projects + "/.incoming"));
}

// probe_empty_path.cpp: Go path.Clean("") is ".", so a tar entry ".pack" is a
// bad entry and must not create projects/<p>.modules/.git.
TEST(GitSource, EmptyModulePathIsRejected) {
    ws::test::TempDir dir;
    std::filesystem::create_directories(dir("projects"));
    std::filesystem::create_directories(dir("state"));
    ws::GitSourceProject project;
    project.name = "probe";
    project.projects = dir("projects");
    project.state = dir("state");
    project.repo = dir("projects") + "/probe.git";
    project.path = dir("checkout");
    const std::string commit = "0123456789012345678901234567890123456789";
    const std::string key = "OVERLAY.commit";
    int len = 0;
    for (;;) {
        const int next = static_cast<int>(std::to_string(len).size() + 1 + key.size() + 1 + commit.size() + 1);
        if (next == len) {
            break;
        }
        len = next;
    }
    const std::string rec = std::to_string(len) + " " + key + "=" + commit + "\n";
    auto hdr = [](const std::string &name, unsigned long size, char typeflag) {
        std::string h(512, '\0');
        std::memcpy(h.data(), name.data(), name.size());
        put_octal(h, 100, 8, typeflag == '0' ? 0600 : 0);
        put_octal(h, 108, 8, 0);
        put_octal(h, 116, 8, 0);
        put_octal(h, 124, 12, size);
        put_octal(h, 136, 12, 0);
        h[156] = typeflag;
        std::memcpy(h.data() + 257, "ustar\0", 6);
        std::memcpy(h.data() + 263, "00", 2);
        put_octal(h, 329, 8, 0);
        put_octal(h, 337, 8, 0);
        return tar_checksum(h);
    };
    std::string tar = hdr("PaxHeaders.0/.pack", rec.size(), 'x');
    tar += rec;
    tar.append((512 - (rec.size() % 512)) % 512, '\0');
    tar += hdr(".pack", 7, '0');
    tar += "GARBAGE";
    tar.append((512 - (7 % 512)) % 512, '\0');
    tar.append(1024, '\0');
    auto got = ws::receive_modules(project, tar);
    ASSERT_FALSE(got.has_value());
    EXPECT_NE(got.error().to_string().find("bad entry"), std::string::npos) << got.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(project.projects + "/probe.modules/.git"));
}

// probe_pax.cpp: a 40-digit pax length is Go's "bad pax length", not abort 134.
TEST(GitSource, HugePaxLengthIsRefusedNotThrown) {
    ws::test::TempDir dir;
    std::filesystem::create_directories(dir("projects"));
    std::filesystem::create_directories(dir("state"));
    ws::GitSourceProject project;
    project.name = "probe";
    project.projects = dir("projects");
    project.state = dir("state");
    project.repo = dir("projects") + "/probe.git";
    project.path = dir("checkout");
    std::string rec(40, '9');
    rec += " OVERLAY.commit=0123456789012345678901234567890123456789\n";
    std::string h(512, '\0');
    std::memcpy(h.data(), "PaxHeaders.0/module.pack", 23);
    put_octal(h, 100, 8, 0);
    put_octal(h, 108, 8, 0);
    put_octal(h, 116, 8, 0);
    put_octal(h, 124, 12, rec.size());
    put_octal(h, 136, 12, 0);
    h[156] = 'x';
    std::memcpy(h.data() + 257, "ustar\0", 6);
    std::memcpy(h.data() + 263, "00", 2);
    put_octal(h, 329, 8, 0);
    put_octal(h, 337, 8, 0);
    std::string tar = tar_checksum(h) + rec;
    tar.append((512 - (rec.size() % 512)) % 512, '\0');
    tar.append(1024, '\0');
    auto got = ws::receive_modules(project, tar);
    ASSERT_FALSE(got.has_value());
    EXPECT_NE(got.error().to_string().find("bad pax length"), std::string::npos) << got.error().to_string();
}

// R13: git_run (through git_capture, the call the service makes) starts git in
// a session of its own. The program is a PATH shim named git, so switching
// git_run back to ovl::sys::spawn_piped makes this assertion fail.
TEST(GitSource, GitChildLeadsItsOwnSession) {
    ws::test::TempDir dir;
    const std::string sid_path = dir("sid");
    const std::string shim = dir("git");
    {
        std::ofstream out(shim);
        out << "#!/usr/bin/python3\n"
            << "import os\n"
            << "open('" << sid_path << "', 'w').write(str(os.getsid(0)) + '\\n')\n";
    }
    ASSERT_EQ(::chmod(shim.c_str(), 0755), 0);
    // glibc execvpe searches the calling process's PATH, not the envp it is
    // about to install. The shim directory has to be first here, or the search
    // finds /usr/bin/git and this test never sees the child git_run started.
    const char *old_path = ::getenv("PATH");
    const std::string saved = old_path == nullptr ? std::string() : old_path;
    ASSERT_EQ(::setenv("PATH", (dir.path() + ":/usr/bin").c_str(), 1), 0);
    const ws::GitCaptured ran = ws::git_capture({"--version"}, {}, {{"PATH", dir.path() + ":/usr/bin"}});
    if (old_path == nullptr) {
        ::unsetenv("PATH");
    } else {
        ::setenv("PATH", saved.c_str(), 1);
    }
    ASSERT_EQ(ran.code, 0) << ran.err << ran.out;
    std::ifstream in(sid_path);
    long sid = -1;
    in >> sid;
    const long self = ws::test::proc_sid(::getpid());
    ASSERT_GT(self, 0);
    EXPECT_GT(sid, 0);
    EXPECT_NE(sid, self);
}
