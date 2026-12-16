// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of the git project lifecycle cases that do not need the Go daemon:
// parseProjectFile (fixture, retired keys, the skill example's folder key,
// the bounded-refusal cases), purgeRefusal, down's owner check, saveState
// against the project-state goldens, and an up -> down -> up -> down -purge
// sequence on a real git source. The kill points of git_source.go up/down
// and journal.go runPurge are killed in a forked child; the parent runs the
// recovery those points converge through.

#include "core/project.hpp"
#include "core/project_claim.hpp"

#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/overlay_base.hpp"
#include "core/snapstore.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#include <string>

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR"
#endif

namespace {

std::string golden_body(const std::string &name) {
    const std::string raw = ws::test::read_file(std::string(WS_FORMATS_DIR) + "/" + name + ".golden");
    EXPECT_TRUE(raw.starts_with("# golden "));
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

ws::ProjectConfig config_of(const std::string &root) {
    ws::ProjectConfig cfg;
    cfg.layout.root = root + "/root";
    cfg.layout.state = root + "/state";
    cfg.layout.projects = root + "/projects";
    cfg.layout.control = root + "/run/control.sock";
    cfg.view = root + "/view";
    cfg.project_paths = {root};
    cfg.lock_wait = std::chrono::seconds{5};
    cfg.lock_timeout = std::chrono::seconds{5};
    for (const std::string &dir : {cfg.layout.root, cfg.layout.state, cfg.layout.projects, cfg.view, root + "/run"}) {
        std::filesystem::create_directories(dir);
    }
    return cfg;
}

struct EnvGuard {
    std::string name;
    std::string old;
    bool had = false;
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

std::string git(const std::vector<std::string> &args, std::string_view input = {}) {
    const auto ran = ws::git_capture(args, input);
    EXPECT_EQ(ran.code, 0) << ran.err;
    std::string out = ran.out;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

std::string pack_of(const std::string &src, const std::string &oid) {
    const auto ran = ws::git_capture({"pack-objects", "--stdout", "-q", "--revs"}, oid + "\n",
                                     {{"GIT_DIR", src + "/.git"},
                                      {"GIT_CONFIG_GLOBAL", "/dev/null"},
                                      {"GIT_CONFIG_SYSTEM", "/dev/null"}});
    EXPECT_EQ(ran.code, 0) << ran.err;
    return ran.out;
}

std::string make_source(const std::string &src) {
    std::filesystem::create_directories(src);
    git({"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "init", "-q"});
    git({"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm", "base",
         "--allow-empty"});
    return git({"-C", src, "rev-parse", "HEAD"});
}

} // namespace

TEST(ProjectState, GoldensByteEqual) {
    const std::string full = ws::project_state_bytes("project: demo\nversion: 1\npath: /srv/demo\n", 3, false, 1000, "overlay");
    EXPECT_EQ(full, golden_body("project-state"));
    const std::string minimal = ws::project_state_bytes("project: old\nversion: 1\n", 1, true, 0, "");
    EXPECT_EQ(minimal, golden_body("project-state-minimal"));
}

TEST(ProjectFile, FixtureAcceptedAndLandingRefused) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    const std::string path = dir.path() + "/warm/warm";
    const std::string harness = "version: 1\nproject: p\npath: " + path + "\n";
    auto ok = ws::parse_project_file(cfg, harness);
    ASSERT_TRUE(ok) << ok.error().to_string();
    EXPECT_EQ(ok->project, "p");
    auto refused = ws::parse_project_file(cfg, "version: 1\nproject: p\nlanding: " + path + "\n");
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().to_string().find("field landing not found"), std::string::npos) << refused.error().to_string();
}

TEST(ProjectFile, SkillFolderAndRetiredKeys) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    const std::string documented =
        "version: 1\nproject: p\nfolder:\n  lease_idle_seconds: 300           # optional\n";
    auto parsed = ws::parse_project_file(cfg, documented);
    ASSERT_TRUE(parsed) << parsed.error().to_string();
    ASSERT_TRUE(parsed->folder.lease_idle_seconds);
    EXPECT_EQ(*parsed->folder.lease_idle_seconds, 300.0);
    auto sandbox = ws::parse_project_file(cfg, "version: 1\nproject: p\nsandbox:\n  network: false\n");
    ASSERT_FALSE(sandbox);
    EXPECT_NE(sandbox.error().to_string().find("sandbox"), std::string::npos);
    auto worktree = ws::parse_project_file(cfg, "version: 1\nproject: p\nworktree:\n  root: /x\n  name: w-{name}\n");
    ASSERT_FALSE(worktree);
    EXPECT_NE(worktree.error().to_string().find("field worktree not found"), std::string::npos) << worktree.error().to_string();
    auto negative = ws::parse_project_file(cfg, "version: 1\nproject: p\nfolder:\n  lease_idle_seconds: -1\n");
    EXPECT_FALSE(negative);
}

std::string go_quote_yaml(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\n') {
            out += "\\n";
        } else if (c < 0x20) {
            constexpr char hex[] = "0123456789abcdef";
            out += "\\x";
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0xf]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

TEST(ProjectFile, RefusalBounded) {
    ws::ProjectConfig cfg;
    cfg.layout.root = "/srv/p/root";
    cfg.layout.state = "/srv/p/state";
    cfg.view = "/srv/p/view";
    cfg.layout.projects = "/srv/p/projects";
    cfg.project_paths = {"/srv"};
    const auto long_value = [](std::string start) {
        start.append(60000, '<');
        return start;
    };
    const std::string ctl = "marker-" + std::string(60000, '\x01');
    struct Case {
        const char *name;
        std::string yml;
        std::string want;
    };
    const std::vector<Case> cases = {
        {"project", "project: " + go_quote_yaml(long_value("marker-")) + "\npath: /srv/x\n", "must match"},
        {"project_ctl", "project: " + go_quote_yaml(ctl) + "\npath: /srv/x\n", "must match"},
        {"project_reserved", "project: " + go_quote_yaml("build-marker-" + std::string(60000, 'a')) + "\npath: /srv/x\n", "starts with build-"},
        {"restart", "project: p\npath: /srv/x\nrestart: " + go_quote_yaml(long_value("marker-")) + "\n", "restart must be no or unless-stopped"},
        {"build_dirs", "project: p\npath: /srv/x\nfolder:\n  build_dirs: [" + go_quote_yaml(long_value("marker:")) + "]\n", "folder.build_dirs entry"},
        {"max_upper_bytes", "project: p\npath: /srv/x\nfolder:\n  max_upper_bytes: " + go_quote_yaml(long_value("marker-")) + "\n", "size"},
        {"path_relative", "project: p\npath: " + go_quote_yaml(long_value("marker-")) + "\n", "must be an absolute canonical path"},
        {"path_prefix", "project: p\npath: " + go_quote_yaml(long_value("/elsewhere/marker-")) + "\n", "is not under an allowed prefix"},
        {"path_overlap", "project: p\npath: " + go_quote_yaml(long_value("/srv/p/state/marker-")) + "\n", "overlaps the pipeline's directory /srv/p/state"},
    };
    for (const Case &c : cases) {
        auto err = ws::parse_project_file(cfg, "version: 1\n" + c.yml);
        ASSERT_FALSE(err) << c.name;
        const std::string msg = err.error().to_string();
        EXPECT_NE(msg.find(c.want), std::string::npos) << c.name << " " << msg.substr(0, 220);
        EXPECT_NE(msg.find("marker"), std::string::npos) << c.name;
        EXPECT_NE(msg.find("more bytes)"), std::string::npos) << c.name << " " << msg.substr(0, 240);
        EXPECT_LT(msg.size(), 900u) << c.name << " refusal is " << msg.size() << " bytes";
    }
    const std::string huge_key(60000, 'k');
    auto key = ws::parse_project_file(cfg, "version: 1\n" + huge_key + ": 1\nproject: p\n");
    ASSERT_FALSE(key);
    EXPECT_EQ(key.error().to_string(), "project file: yaml: line 2: could not find expected ':'");
}

TEST(ProjectFile, ProblemsCapped) {
    ws::ProjectConfig cfg;
    cfg.layout.root = "/srv/p/root";
    cfg.layout.state = "/srv/p/state";
    cfg.layout.projects = "/srv/p/projects";
    cfg.project_paths = {"/srv"};
    struct Case {
        const char *name;
        std::string entry;
        int n;
    };
    const std::vector<Case> cases = {
        {"short", ":", 20},
        {"marker", "marker:", 20},
        {"escape_heavy", std::string("marker:") + std::string(60, '\x01'), 20},
        {"lt_heavy", std::string("marker:") + std::string(60, '<'), 20},
    };
    for (const Case &c : cases) {
        std::string yml = "version: 1\nproject: p\npath: /srv/x\nfolder:\n  build_dirs:\n";
        for (int i = 0; i < c.n; ++i) {
            yml += "  - " + go_quote_yaml(c.entry) + "\n";
        }
        auto err = ws::parse_project_file(cfg, yml);
        ASSERT_FALSE(err) << c.name;
        const std::string msg = err.error().to_string();
        EXPECT_NE(msg.find("; and "), std::string::npos) << c.name << " " << msg.substr(msg.size() > 180 ? msg.size() - 180 : 0);
        EXPECT_LT(msg.size(), 900u) << c.name;
    }
}

// A decode that fails lists the same bounded number of problems a schema
// refusal does: the file is the client's, so its number of errors must not
// set the size of the refusal.
TEST(ProjectFile, DecodeErrorsBounded) {
    ws::ProjectConfig cfg;
    cfg.project_paths = {"/srv"};
    constexpr int kKeys = 7000;
    struct Case {
        const char *name;
        std::string yml;
        const char *want;
    };
    std::vector<Case> cases = {{"unknown", "version: 1\nproject: p\n", "field unknown_9 not found"},
                               {"duplicate", "version: 1\n", "mapping key \"project\" already defined at line 2"}};
    for (int i = 0; i < kKeys; ++i) {
        cases[0].yml += "unknown_" + std::to_string(i) + ": x\n";
        cases[1].yml += "project: p\n";
    }
    for (const Case &c : cases) {
        auto err = ws::parse_project_file(cfg, c.yml);
        ASSERT_FALSE(err) << c.name;
        const std::string msg = err.error().to_string();
        EXPECT_NE(msg.find(c.want), std::string::npos) << c.name << " " << msg.substr(0, 220);
        EXPECT_NE(msg.find("\n  and "), std::string::npos) << c.name << " " << msg.substr(msg.size() > 180 ? msg.size() - 180 : 0);
        EXPECT_LT(msg.size(), 1024u) << c.name << " refusal is " << msg.size() << " bytes";
    }
}

// The byte bound applies to a decode error too (project.go decodeError): ten
// unknown keys of about 1000 bytes each are ten lines of the decoder's own
// making, and the client's key lengths must not set the size of the refusal.
TEST(ProjectFile, DecodeErrorsBytesBounded) {
    ws::ProjectConfig cfg;
    cfg.project_paths = {"/srv"};
    std::string yml = "version: 1\nproject: p\n";
    for (int i = 0; i < 10; ++i) {
        yml += "unknown_" + std::to_string(i) + "_" + std::string(990, 'k') + ": x\n";
    }
    auto err = ws::parse_project_file(cfg, yml);
    ASSERT_FALSE(err);
    const std::string msg = err.error().to_string();
    EXPECT_LT(msg.size(), 1024u) << "refusal is " << msg.size() << " bytes";
    EXPECT_NE(msg.find("\n  and "), std::string::npos) << "refusal drops the count: " << msg.substr(0, 160);
}

TEST(ProjectUp, CollisionRefusalBounded) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    const std::string long_path = "/srv/" + std::string(30000, '<');
    const std::string path = long_path + "/marker-" + std::string(30000, '<');
    ASSERT_TRUE(ws::atomic_write(cfg.layout.projects + "/other.claim", "[\"" + long_path + "\"]"));
    auto err = ws::claim(cfg.layout, {}, "p", path, std::chrono::seconds{5});
    ASSERT_FALSE(err);
    const std::string msg = err.error().to_string();
    EXPECT_NE(msg.find("overlaps the claim of project other: /srv/<"), std::string::npos) << msg.substr(0, 300);
    EXPECT_NE(msg.find("more bytes)"), std::string::npos) << msg.substr(0, 300);
    EXPECT_LT(msg.size(), 900u) << msg.size();
}

TEST(ProjectFile, ReservedPrefixAndVersion) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    auto reserved = ws::parse_project_file(cfg, "version: 1\nproject: build-demo\n");
    ASSERT_FALSE(reserved);
    EXPECT_NE(reserved.error().to_string().find("reserved snapshot prefix"), std::string::npos);
    auto version = ws::parse_project_file(cfg, "version: 2\nproject: demo\n");
    ASSERT_FALSE(version);
    EXPECT_NE(version.error().to_string().find("version must be 1, got 2"), std::string::npos);
}

TEST(PurgeRefusal, WhoMayPurge) {
    struct Case {
        const char *name;
        int64_t owner;
        int uid;
        bool client;
        const char *want;
    };
    const Case cases[] = {
        {"owner", 1000, 1000, true, ""},
        {"other uid", 1000, 1001, true, "created by uid 1000"},
        {"no recorded owner", 0, 1000, true, "has no recorded owner, so only the operator"},
        {"operator", 1000, 0, false, ""},
        {"operator, no owner", 0, 0, false, ""},
    };
    for (const Case &c : cases) {
        auto err = ws::purge_refusal("base", c.owner, c.uid, c.client);
        if (c.want[0] == '\0') {
            EXPECT_TRUE(err) << c.name << " " << (err ? "" : err.error().to_string());
        } else {
            ASSERT_FALSE(err) << c.name;
            EXPECT_NE(err.error().to_string().find(c.want), std::string::npos) << c.name << " " << err.error().to_string();
            EXPECT_EQ(err.error().errno_value, EINVAL) << c.name;
        }
    }
}

TEST(ProjectDown, RefusesOtherOwnersPurge) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    ws::ProjectRecord record;
    record.name = "base";
    record.file_text = "version: 1\nproject: base\n";
    record.epoch = 1;
    record.owner = 4242;
    record.kind = "git";
    ASSERT_TRUE(ws::save_project_state(cfg, record));
    EnvGuard peer("BUILD_SNAPSHOTTER_PEER_UID", "1000");
    auto refused = ws::project_down(cfg, "base", true);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().to_string().find("created by uid 4242"), std::string::npos) << refused.error().to_string();
    EXPECT_NE(refused.error().to_string().find("your uid 1000"), std::string::npos);
    auto loaded = ws::load_project(cfg, "base");
    ASSERT_TRUE(loaded);
    EXPECT_FALSE(loaded->down);
    EXPECT_EQ(loaded->owner, 4242);
    ::setenv("BUILD_SNAPSHOTTER_PEER_UID", "4242", 1);
    // Go's next failure is "no plugin". This slice opens the local store, so
    // the owner's purge completes. Either way the owner check must not refuse.
    auto owner = ws::project_down(cfg, "base", true);
    if (!owner) {
        EXPECT_EQ(owner.error().to_string().find("only that uid"), std::string::npos) << owner.error().to_string();
    } else {
        EXPECT_NE(owner->line.find("purged"), std::string::npos) << owner->line;
    }
}

TEST(ProjectLifecycle, FastForwardLogsTheDurablePublishedAdvance) {
    ws::test::TempDir dir;
    EnvGuard tmp("TMPDIR", dir.path());
    auto cfg = config_of(dir.path());
    const std::string src = dir.path() + "/src";
    const std::string first = make_source(src);
    const std::string file = "version: 1\nproject: demo\n";
    ASSERT_TRUE(ws::project_up(cfg, file, pack_of(src, first), nullptr, first));

    git({"-C", src, "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid", "commit", "-qm", "next",
         "--allow-empty"});
    const std::string next = git({"-C", src, "rev-parse", "HEAD"});
    std::vector<std::pair<std::string, std::vector<ws::Attr>>> logs;
    cfg.info = [&logs](std::string_view msg, std::vector<ws::Attr> attrs) {
        logs.emplace_back(std::string(msg), std::move(attrs));
    };
    auto up = ws::project_up(cfg, file, pack_of(src, next), nullptr, next);
    ASSERT_TRUE(up) << up.error().to_string();
    ASSERT_EQ(logs.size(), 2u);
    EXPECT_EQ(logs[0].first, "published line advanced");
    ASSERT_EQ(logs[0].second.size(), 3u);
    EXPECT_EQ(logs[0].second[0].key, "project");
    EXPECT_EQ(logs[0].second[0].text, "demo");
    EXPECT_EQ(logs[0].second[1].key, "from");
    EXPECT_EQ(logs[0].second[1].text, first);
    EXPECT_EQ(logs[0].second[2].key, "to");
    EXPECT_EQ(logs[0].second[2].text, next);
    EXPECT_EQ(logs[1].first, "project up");
}

TEST(ProjectLifecycle, UpDownUpPurgeOnARealGitSource) {
    ws::test::TempDir dir;
    EnvGuard tmp("TMPDIR", dir.path());
    auto cfg = config_of(dir.path());
    const std::string src = dir.path() + "/src";
    const std::string tip = make_source(src);
    const std::string pack = pack_of(src, tip);
    const std::string file = "version: 1\nproject: demo\n";
    auto up = ws::project_up(cfg, file, pack, nullptr, tip);
    ASSERT_TRUE(up) << up.error().to_string();
    EXPECT_EQ(up->epoch, 1);
    EXPECT_EQ(up->published, tip);
    EXPECT_NE(up->line.find("project demo is up"), std::string::npos) << up->line;
    EXPECT_TRUE(std::filesystem::exists(cfg.layout.projects + "/demo.git/refs/heads/published"));
    EXPECT_EQ(ws::test::read_file(cfg.layout.projects + "/demo.git/refs/heads/published"), tip + "\n");
    auto record = ws::load_project(cfg, "demo");
    ASSERT_TRUE(record) << record.error().to_string();
    EXPECT_FALSE(record->down);
    EXPECT_EQ(record->kind, "git");
    EXPECT_EQ(record->file_text, file);

    auto down = ws::project_down(cfg, "demo", false);
    ASSERT_TRUE(down) << down.error().to_string();
    EXPECT_NE(down->line.find("nothing deleted"), std::string::npos) << down->line;
    record = ws::load_project(cfg, "demo");
    ASSERT_TRUE(record);
    EXPECT_TRUE(record->down);
    EXPECT_TRUE(std::filesystem::exists(cfg.layout.projects + "/demo.git"));

    auto again = ws::project_up(cfg, file, {}, nullptr, {});
    ASSERT_TRUE(again) << again.error().to_string();
    EXPECT_NE(again->line.find("seeded false"), std::string::npos) << again->line;
    record = ws::load_project(cfg, "demo");
    ASSERT_TRUE(record);
    EXPECT_FALSE(record->down);

    auto purged = ws::project_down(cfg, "demo", true);
    ASSERT_TRUE(purged) << purged.error().to_string();
    EXPECT_NE(purged->line.find("is purged"), std::string::npos) << purged->line;
    EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.git"));
    EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.json"));
    EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.claim"));
    auto gone = ws::load_project(cfg, "demo");
    EXPECT_FALSE(gone);
    EXPECT_EQ(gone.error().errno_value, ENOENT);
}

// Go's loadProject and parseProjectFile return usageError for a missing
// projects directory, an invalid project name and a stored project file that
// does not parse or validate (project.go:334, 380, 408, 425), so the command
// exits 2; a missing record and an unreadable record are ordinary failures
// (exit 1). The measured folder -op tick exits agree.
TEST(ProjectLoad, RefusalsCarryGoUsageClass) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    auto missing = ws::load_project(cfg, "missing");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().classification, ws::IoError::Classification::Default);
    EXPECT_EQ(missing.error().to_string(), "project missing does not exist on this service");
    auto bad_name = ws::load_project(cfg, "Bad_Name");
    ASSERT_FALSE(bad_name);
    EXPECT_EQ(bad_name.error().classification, ws::IoError::Classification::Usage);
    {
        std::ofstream record(cfg.layout.projects + "/demo.json");
        record << "{\"file\":\"version: [unclosed\\n\",\"epoch\":1}\n";
    }
    auto broken_file = ws::load_project(cfg, "demo");
    ASSERT_FALSE(broken_file);
    EXPECT_EQ(broken_file.error().classification, ws::IoError::Classification::Usage);
    auto no_projects = cfg;
    no_projects.layout.projects.clear();
    auto refused = ws::load_project(no_projects, "demo");
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().classification, ws::IoError::Classification::Usage);
    EXPECT_EQ(refused.error().to_string(), "config " + cfg.config_path + " has no projects directory");
}

// releaseProjectSnapshots takes the maintenance gate and then the maintenance
// lock, each with a bounded wait (lockMaintenance, ops.go:252-259, not a zero
// wait). This test holds the maintenance lock: the release refuses with
// flockWithin's text after the 200ms wait, naming the holder, and nothing was
// removed; released, the same call then removes the snapshot.
TEST(ProjectDown, ReleaseRefusesAHeldMaintenanceLockNamingTheHolder) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(store->prepare("demo.1.dir-1", ""));
    const std::string maint = cfg.layout.state + "/locks/maintenance.lock";
    std::filesystem::create_directories(cfg.layout.state + "/locks");
    const int fd = ::open(maint.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::flock(fd, LOCK_EX), 0);
    auto released = ws::release_project_snapshots(cfg.layout, "demo", std::chrono::milliseconds{200});
    ASSERT_FALSE(released);
    EXPECT_EQ(released.error().errno_value, ETIMEDOUT);
    EXPECT_EQ(released.error().to_string(), "lock maintenance (" + maint +
                                                ") not acquired within 200ms; held by pids " +
                                                std::to_string(::getpid()));
    auto stayed = store->stat("demo.1.dir-1");
    EXPECT_TRUE(stayed) << (stayed ? "" : stayed.error().text);
    ASSERT_EQ(::flock(fd, LOCK_UN), 0);
    ::close(fd);
    auto after = ws::release_project_snapshots(cfg.layout, "demo", std::chrono::milliseconds{200});
    ASSERT_TRUE(after) << after.error().to_string();
    EXPECT_EQ(*after, 1);
    store->close();
}

// Go's missingRuntime for an overlay base: a missing landing path and a
// version whose committed snapshot was lost are named together. Restoring that
// snapshot changes only the generation half; restoring the path clears both.
TEST(ProjectRuntime, MissingRuntimeNamesPathAndOverlayGeneration) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    auto cfg = config_of(dir.path());
    ASSERT_EQ(::mkdir((dir.path() + "/landing").c_str(), 0700), 0);
    ws::ProjectRecord project;
    project.name = "ov";
    project.epoch = 1;
    project.kind = "overlay";
    project.file.path = dir.path() + "/landing";
    ws::OverlayConfig overlay;
    overlay.layout = cfg.layout;
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(overlay, project.name, versions));

    auto absent = ws::missing_runtime(cfg, project);
    ASSERT_TRUE(absent) << absent.error().to_string();
    EXPECT_TRUE(absent->generation_missing);
    EXPECT_EQ(absent->missing, "the snapshot of its published line (epoch 1)");

    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(store->prepare("seed-ov", ""));
    ASSERT_TRUE(store->commit("ov.1.dir-1", "seed-ov"));
    const std::string vanished = project.file.path;
    ASSERT_EQ(::rmdir(vanished.c_str()), 0);
    auto path_only = ws::missing_runtime(cfg, project);
    ASSERT_TRUE(path_only) << path_only.error().to_string();
    EXPECT_FALSE(path_only->generation_missing);
    EXPECT_EQ(path_only->missing, "its path " + vanished);
}

TEST(ProjectRecovery, FinishExistingUpClearsDown) {
    ws::test::TempDir dir;
    auto cfg = config_of(dir.path());
    ws::set_project_recovery_config(cfg);
    ws::ProjectRecord record;
    record.name = "demo";
    record.file_text = "version: 1\nproject: demo\n";
    record.epoch = 4;
    record.down = true;
    record.kind = "git";
    ASSERT_TRUE(ws::save_project_state(cfg, record));
    {
        auto hold = ws::write_up_journal(cfg.layout, "demo", 9);
        ASSERT_TRUE(hold) << hold.error().to_string();
    }
    struct Sink : ws::AuditRecordSink {
        std::string message;
        int64_t epoch = 0;
        void record(ws::Level, std::string_view message, std::vector<ws::Attr> attrs) override {
            this->message = std::string(message);
            for (const ws::Attr &attr : attrs) {
                if (attr.key == "epoch") {
                    epoch = attr.i;
                }
            }
        }
    } sink;
    ws::finish_ups(cfg.layout, &sink);
    EXPECT_FALSE(std::filesystem::exists(ws::up_journal_path(cfg.layout, "demo")));
    auto loaded = ws::load_project(cfg, "demo");
    ASSERT_TRUE(loaded) << loaded.error().to_string();
    EXPECT_FALSE(loaded->down);
    EXPECT_EQ(loaded->epoch, 4);
    EXPECT_EQ(sink.message, "killed up rolled forward: project up");
    EXPECT_EQ(sink.epoch, 4);
    ws::set_project_recovery_config(std::nullopt);
}

#if defined(WS_TESTHOOKS)

TEST(ProjectKillPoints, ForkedChildConverges) {
    const char *points[] = {"up-journaled", "up-canonical", "up-seeded", "up-state-saved",
                            "down-state-saved", "down-released-one", "purge-journaled", "purge-removing"};
    for (const char *point : points) {
        ws::test::TempDir dir;
        EnvGuard tmp("TMPDIR", dir.path());
        auto cfg = config_of(dir.path());
        const std::string src = dir.path() + "/src";
        const std::string tip = make_source(src);
        const std::string pack = pack_of(src, tip);
        const std::string file = "version: 1\nproject: demo\n";
        const bool fresh = std::string(point) == "up-journaled" || std::string(point) == "up-canonical";
        if (!fresh) {
            auto up = ws::project_up(cfg, file, pack, nullptr, tip);
            ASSERT_TRUE(up) << point << " " << up.error().to_string();
            if (std::string(point) == "down-released-one" || std::string(point) == "purge-journaled" ||
                std::string(point) == "purge-removing") {
                auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
                ASSERT_TRUE(store) << point << " " << store.error().text;
                const std::string parent = "demo.1.git-" + std::string(40, 'a');
                const std::string child = "demo.1.git-" + std::string(40, 'b');
                ASSERT_TRUE(store->prepare("active", "")) << store->prepare("active", "").error().text;
                ASSERT_TRUE(store->commit(parent, "active")) << store->commit(parent, "active").error().text;
                ASSERT_TRUE(store->prepare("active2", parent));
                ASSERT_TRUE(store->commit(child, "active2"));
                store->close();
            }
            if (std::string(point) == "up-seeded" || std::string(point) == "up-state-saved") {
                auto down = ws::project_down(cfg, "demo", false);
                ASSERT_TRUE(down) << down.error().to_string();
            }
        }
        const pid_t pid = ::fork();
        ASSERT_GE(pid, 0) << point;
        if (pid == 0) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point, 1);
            std::expected<ws::ProjectOutcome, ws::IoError> ran = std::unexpected(ws::IoError{0});
            if (std::string(point) == "up-journaled" || std::string(point) == "up-canonical" ||
                std::string(point) == "up-seeded" || std::string(point) == "up-state-saved") {
                const std::string objects = fresh ? pack : std::string{};
                const std::string tip_arg = fresh ? tip : std::string{};
                ran = ws::project_up(cfg, file, objects, nullptr, tip_arg);
            } else {
                ran = ws::project_down(cfg, "demo", point[0] != 'd' || std::string(point) != "down-state-saved");
            }
            ::_exit(ran ? 0 : 2);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid) << point;
        EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << point << " status " << status;

        if (std::string(point) == "up-journaled" || std::string(point) == "up-canonical") {
            if (std::string(point) == "up-journaled") {
                const std::string journal = ws::test::read_file(ws::up_journal_path(cfg.layout, "demo"));
                std::string body = golden_body("up-journal");
                const auto pid_at = body.find("<volatile:pid>");
                ASSERT_NE(pid_at, std::string::npos);
                auto parsed = ws::json::parse(journal);
                ASSERT_TRUE(parsed) << journal;
                body.replace(pid_at, std::string("<volatile:pid>").size(), std::to_string(parsed->field("pid")->integer()));
                std::string got = journal;
                const std::string from = cfg.layout.projects;
                for (std::size_t at = 0; (at = got.find(from, at)) != std::string::npos; at += std::string("/corpus/projects").size()) {
                    got.replace(at, from.size(), "/corpus/projects");
                }
                EXPECT_EQ(got, body) << point;
            }
            ws::finish_ups(cfg.layout, nullptr);
            EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.git")) << point;
            EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.json")) << point;
            EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.claim")) << point;
            EXPECT_FALSE(std::filesystem::exists(ws::up_journal_path(cfg.layout, "demo"))) << point;
            auto restored = ws::project_up(cfg, file, pack, nullptr, tip);
            EXPECT_TRUE(restored) << point << " " << restored.error().to_string();
        } else if (std::string(point) == "up-seeded" || std::string(point) == "up-state-saved") {
            ws::set_project_recovery_config(cfg);
            ws::finish_ups(cfg.layout, nullptr);
            ws::set_project_recovery_config(std::nullopt);
            auto loaded = ws::load_project(cfg, "demo");
            ASSERT_TRUE(loaded) << point << " " << loaded.error().to_string();
            EXPECT_FALSE(loaded->down) << point;
            EXPECT_FALSE(std::filesystem::exists(ws::up_journal_path(cfg.layout, "demo"))) << point;
        } else if (std::string(point) == "down-state-saved") {
            auto loaded = ws::load_project(cfg, "demo");
            ASSERT_TRUE(loaded) << loaded.error().to_string();
            EXPECT_TRUE(loaded->down);
            EXPECT_TRUE(std::filesystem::exists(cfg.layout.projects + "/demo.git"));
        } else if (std::string(point) == "down-released-one") {
            EXPECT_TRUE(std::filesystem::exists(ws::release_journal_path(cfg.layout, "demo"))) << point;
            ws::finish_releases(cfg.layout);
            EXPECT_FALSE(std::filesystem::exists(ws::release_journal_path(cfg.layout, "demo")));
            auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
            ASSERT_TRUE(store);
            auto left = store->walk([&](const ws::SnapInfo &info) -> std::expected<void, ws::SnapError> {
                EXPECT_FALSE(info.name.starts_with("demo.")) << info.name;
                return {};
            });
            EXPECT_TRUE(left) << left.error().text;
            store->close();
        } else {
            EXPECT_TRUE(std::filesystem::exists(ws::purge_journal_path(cfg.layout, "demo"))) << point;
            if (std::string(point) == "purge-journaled") {
                const std::string journal = ws::test::read_file(ws::purge_journal_path(cfg.layout, "demo"));
                auto parsed = ws::json::parse(journal);
                ASSERT_TRUE(parsed) << journal;
                EXPECT_EQ(parsed->field("project")->str(), "demo");
            }
            ws::finish_purges(cfg.layout);
            EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.git")) << point;
            EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/demo.json")) << point;
            EXPECT_FALSE(std::filesystem::exists(ws::purge_journal_path(cfg.layout, "demo"))) << point;
            auto restored = ws::project_up(cfg, file, pack, nullptr, tip);
            EXPECT_TRUE(restored) << point << " " << restored.error().to_string();
        }
    }
}

#endif
