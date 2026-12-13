// SPDX-License-Identifier: GPL-2.0-or-later
//
// The restore harness (port of internal/engine/folder_restore_diff_test.go):
// the C++ job (run_restore) against the outcomes the deleted Python script gave
// on its seeded fixtures before it was deleted (C3's record, swarm/
// C3-restore.md). Each fixture seeds a canonical repository, a lower checkout,
// a shadow repository with the record's commit and a folder record, runs the
// restore, and compares, as the Go test compares: the exit status and stderr's
// last line with the fixture's directory made relative, the report without its
// object ids (canonicalJSON), M_tree where the fixture names it (the Go
// fixtures name none), the upper's tree exactly, and whether a plan was
// written.
//
// One divergence from the Python is stated where it happens
// (record-without-modes): the Python died in apply with KeyError after
// writing the plan; the port refuses the record before planning (exit 3).
//
// The kill points (journalPoints() folder-rechain at runRestoreGoWith and
// applyRestore, journalpoints.go:76, :79) are covered by KillPointsConverge:
// a child killed at each is finished by the next run, which resumes the plan
// and reaches the clean run's result.

#include <signal.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/folder_rechain.hpp"
#include "core/folder_restore.hpp"
#include "core/journal_points.hpp"
#include "core/json_go.hpp"
#include "support.hpp"
#include "sys/process.hpp"

#ifndef WS_RESTORE_CHILD
#error "WS_RESTORE_CHILD"
#endif

namespace {
namespace fs = std::filesystem;

// ---- a shell-free child runner (git, tar) --------------------------------
//
// The Go test shells out for git and tar; a C++ test cannot assume a shell
// pattern's quoting, so the runners here take argv and a byte string to pipe
// in and return exit status, stdout and stderr.

struct Run {
    int code = 0;
    std::string out;
    std::string err;
};

Run run_argv(const std::string &program, const std::vector<std::string> &args, std::string_view input,
             const std::vector<std::pair<std::string, std::string>> &env) {
    auto spawned = ovl::sys::spawn_piped(program, args, env, "/");
    if (!spawned) {
        ADD_FAILURE() << "spawn " << program << ": " << std::strerror(spawned.error());
        return Run{-1, {}, {}};
    }
    std::size_t off = 0;
    while (off < input.size()) {
        const ssize_t n = ::write(spawned->stdin_write.as_raw_fd(), input.data() + off, input.size() - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    spawned->stdin_write = ovl::sys::UniqueFd();
    Run result;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(spawned->stdout_read.as_raw_fd(), buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        result.out.append(buf, static_cast<std::size_t>(n));
    }
    for (;;) {
        const ssize_t n = ::read(spawned->stderr_read.as_raw_fd(), buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        result.err.append(buf, static_cast<std::size_t>(n));
    }
    auto waited = ovl::sys::wait(spawned->pid);
    result.code = waited ? *waited : -1;
    return result;
}

std::string rtrim(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

// restoreGit: git with the engine's identity on GITDIR.
std::string restore_git(const std::string &gitdir, const std::vector<std::string> &args) {
    std::vector<std::string> full = {"--git-dir=" + gitdir};
    full.insert(full.end(), args.begin(), args.end());
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_SYSTEM", "/dev/null"},
        {"GIT_AUTHOR_NAME", "a"},           {"GIT_AUTHOR_EMAIL", "a@b"},
        {"GIT_COMMITTER_NAME", "a"},        {"GIT_COMMITTER_EMAIL", "a@b"},
    };
    const Run ran = run_argv("git", full, {}, env);
    if (ran.code != 0) {
        ADD_FAILURE() << "git " << rtrim(ran.err);
        return {};
    }
    return rtrim(ran.out);
}

void write_file(const fs::path &path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::FILE *f = std::fopen(path.c_str(), "wb");
    ASSERT_NE(f, nullptr) << path;
    std::fprintf(stderr, "DIAGW size=%zu d0=%02x d1=%02x path=%s\n", data.size(), (unsigned char)data[0],
                 (unsigned char)(data.size() > 1 ? data[1] : 0), path.c_str());
    ASSERT_EQ(std::fwrite(data.data(), 1, data.size(), f), data.size()) << path;
    ASSERT_EQ(std::fclose(f), 0) << path;
}

using Files = std::map<std::string, std::pair<std::string, std::string>>; // path -> {mode, content}

// mkTree: FILES as a tree written in GITDIR's objects.
std::string mk_tree(const std::string &gitdir, const Files &files) {
    const std::string idx = gitdir + ".mk-index-" + std::to_string(::getpid()) + "-" + std::to_string(rand());
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_SYSTEM", "/dev/null"}, {"GIT_INDEX_FILE", idx}};
    for (const auto &kv : files) {
        const Run blob = run_argv("git", {"--git-dir=" + gitdir, "hash-object", "-w", "--stdin"}, kv.second.second, env);
        if (blob.code != 0) {
            ADD_FAILURE() << "hash-object " << kv.first << ": " << rtrim(blob.err);
            return {};
        }
        const Run added = run_argv("git",
                                   {"--git-dir=" + gitdir, "update-index", "--add", "--cacheinfo", kv.second.first,
                                    rtrim(blob.out), kv.first},
                                   {}, env);
        if (added.code != 0) {
            ADD_FAILURE() << "update-index " << kv.first << ": " << rtrim(added.err);
            return {};
        }
    }
    const Run tree = run_argv("git", {"--git-dir=" + gitdir, "write-tree"}, {}, env);
    if (tree.code != 0) {
        ADD_FAILURE() << "write-tree: " << rtrim(tree.err);
        return {};
    }
    ::unlink(idx.c_str());
    return rtrim(tree.out);
}

std::string commit_tree(const std::string &gitdir, const std::string &tree, const std::vector<std::string> &parents,
                        const std::string &message) {
    std::vector<std::string> args = {"--git-dir=" + gitdir, "commit-tree", tree};
    for (const std::string &p : parents) {
        args.push_back("-p");
        args.push_back(p);
    }
    args.push_back("-m");
    args.push_back(message);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_SYSTEM", "/dev/null"},
        {"GIT_AUTHOR_NAME", "a"},           {"GIT_AUTHOR_EMAIL", "a@b"},
        {"GIT_COMMITTER_NAME", "a"},        {"GIT_COMMITTER_EMAIL", "a@b"},
    };
    const Run ran = run_argv("git", args, {}, env);
    if (ran.code != 0) {
        ADD_FAILURE() << "commit-tree: " << rtrim(ran.err);
        return {};
    }
    return rtrim(ran.out);
}

// ---- the fixture (folder_restore_diff_test.go:34-87) ----------------------

struct UpperEntry {
    std::string path;
    std::string mode; // 100644, 100755, 120000
    std::string target;
    bool dir = false;
};

struct ShadowSeed {
    Files w;
    Files index;
    std::map<std::string, std::string> modes;
    std::string head; // "" = base
    std::string taken;
};

// restoreOutcome: the Go struct's fields, the report as Go holds it.
struct RestoreOutcome {
    int exit = 0;
    std::string stderr_text;
    std::optional<ws::json::Value> report;
    std::vector<std::string> upper;
    bool plan = false;
};

struct Fixture {
    Files base;
    Files lower;
    bool have_lower = false;
    std::vector<UpperEntry> upper;
    ShadowSeed shadow;
    std::string break_shadow_ref;
    bool no_shadow_repo = false;
    bool rerun = false;
    bool modes_nil = false;
    std::string old_base;
    Files advance;
    Files agent;
    std::string record_base;
    RestoreOutcome want;
};

// ---- the seed (seedRestoreFixture) ----------------------------------------

struct Seed {
    std::string d;
    std::string lower;
    std::string upper;
    std::string plan;
    std::string base;
    std::string old_base;
    ws::FolderRecord record;
};

bool seed_fixture(const ws::test::TempDir &dir, const Fixture &f, Seed &seed) {
    const std::string d = dir.path();
    auto git = [&](const std::string &gd, const std::vector<std::string> &args) { return restore_git(gd, args); };
    auto commit_of = [&](const Files &files, const std::string &msg) {
        return commit_tree(d + "/canon.git", mk_tree(d + "/canon.git", files), {}, msg);
    };
    const std::string canon = d + "/canon.git";
    fs::create_directories(canon);
    git(canon, {"init", "-q", "--bare"});
    const std::string base = commit_of(f.base, "base");
    std::string new_base = base;
    if (!f.advance.empty()) {
        Files files = f.base;
        for (const auto &kv : f.advance) {
            files[kv.first] = kv.second;
        }
        new_base = commit_tree(canon, mk_tree(canon, files), {base}, "published advance");
    }
    const std::string lower_commit = f.have_lower ? commit_of(f.lower, "lower") : base;
    // The lower as a checkout (a snapshot's tree extracted).
    const std::string lower = d + "/lower";
    fs::create_directories(lower);
    const Run tar = run_argv("git", {"--git-dir=" + canon, "archive", lower_commit}, {}, {});
    EXPECT_EQ(tar.code, 0) << rtrim(tar.err);
    const Run untar = run_argv("tar", {"-x", "-C", lower}, tar.out, {});
    EXPECT_EQ(untar.code, 0) << rtrim(untar.err);
    if (tar.code != 0 || untar.code != 0) {
        return false;
    }
    // The upper the run starts from.
    const std::string upper = d + "/upper";
    fs::create_directories(upper);
    for (const UpperEntry &e : f.upper) {
        const fs::path p = fs::path(upper) / e.path;
        if (e.dir) {
            fs::create_directories(p);
            continue;
        }
        fs::create_directories(p.parent_path());
        if (e.mode == "120000") {
            if (::symlink(e.target.c_str(), p.c_str()) != 0) {
                ADD_FAILURE() << "symlink " << p << ": " << std::strerror(errno);
                return false;
            }
            continue;
        }
        const mode_t perm = e.mode == "100755" ? 0755 : 0644;
        write_file(p, e.target);
        if (::chmod(p.c_str(), perm) != 0) {
            ADD_FAILURE() << "chmod " << p << ": " << std::strerror(errno);
            return false;
        }
    }
    // The shadow repository: the record's commit under the shadow ref.
    const std::string shadow = d + "/p/shadows/f.git";
    if (!f.no_shadow_repo) {
        fs::create_directories(d + "/p/shadows");
        git(shadow, {"init", "-q", "--bare"});
        fs::create_directories(shadow + "/objects/info");
        write_file(shadow + "/objects/info/alternates", canon + "/objects\n");
    }
    std::string head = f.shadow.head;
    if (!f.agent.empty()) {
        Files files = f.base;
        for (const auto &kv : f.agent) {
            files[kv.first] = kv.second;
        }
        head = commit_tree(canon, mk_tree(canon, files), {base}, "agent");
    }
    if (head.empty()) {
        head = base;
    }
    if (!f.no_shadow_repo) {
        const std::string itree = f.agent.empty() ? git(canon, {"rev-parse", base + "^{tree}"})
                                                  : git(canon, {"rev-parse", head + "^{tree}"});
        const std::string ic = commit_tree(shadow, itree, {head}, "folder shadow: index");
        const std::string wtree = mk_tree(shadow, f.shadow.w);
        std::string rec_base = base;
        if (!f.record_base.empty()) {
            rec_base = new_base;
        }
        // The record as encoding/json writes it (a map: keys sorted).
        std::vector<std::pair<std::string, ws::json::Value>> modes;
        for (const auto &kv : f.shadow.modes) {
            modes.emplace_back(kv.first, ws::json::Value::string(kv.second));
        }
        std::vector<std::pair<std::string, ws::json::Value>> fields = {
            {"base", ws::json::Value::string(rec_base)},
            {"folder", ws::json::Value::string("f")},
            {"head", ws::json::Value::string(head)},
            {"index_tree", ws::json::Value::string(itree)},
            {"refs", ws::json::Value::object({})},
        };
        if (!f.modes_nil) {
            fields.emplace_back("modes", ws::json::Value::object(modes));
        }
        fields.emplace_back("taken", ws::json::Value::string(f.shadow.taken));
        std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        const std::string body = ws::json::Value::object(fields).dump();
        const std::string commit = commit_tree(shadow, wtree, {head, ic}, "folder shadow: f\n\n" + body);
        if (f.break_shadow_ref != "absent") {
            const std::string ref = f.break_shadow_ref.empty() ? commit : f.break_shadow_ref;
            git(shadow, {"update-ref", "refs/overlayfs-pipeline/shadow/f", ref});
        }
    }
    const std::string repo = d + "/p/folders/f.git";
    fs::create_directories(d + "/p/folders");
    git(repo, {"init", "-q", "--bare"});
    const std::string hooks = d + "/hooks";
    fs::create_directories(hooks);
    fs::create_directories(d + "/work");
    seed = Seed{};
    seed.d = d;
    seed.lower = lower;
    seed.base = new_base;
    seed.old_base = f.old_base.empty() ? base : f.old_base;
    seed.plan = d + "/plan";
    seed.record.id = "f";
    seed.record.project = "p";
    seed.record.kind = "git";
    seed.record.store = d + "/store";
    seed.record.build_dirs = {};
    seed.record.lowers = {lower};
    ws::FolderGit part;
    part.base = base;
    part.repo = repo;
    part.canonical = canon;
    part.empty_hooks = hooks;
    seed.record.git = part;
    fs::create_directories(seed.record.store);
    fs::rename(upper, seed.record.store + "/upper");
    fs::create_directories(seed.record.store + "/work");
    fs::create_directories(seed.record.store + "/trash");
    fs::create_directories(d + "/p/gitviews");
    seed.upper = seed.record.store + "/upper";
    return true;
}

std::string perm_string(mode_t mode);

// upperSnapshot: every file, link and directory of UPPER, relative, sorted,
// as "path mode content" (a link: its target; a directory: "d").
std::vector<std::string> upper_snapshot(const std::string &upper) {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(upper, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        const std::string rel = fs::relative(it->path(), upper);
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            out.push_back(rel + " d");
        } else if (S_ISLNK(st.st_mode)) {
            char target[4096] = {};
            const ssize_t n = ::readlink(it->path().c_str(), target, sizeof target - 1);
            out.push_back(rel + " l " + std::string(target, n < 0 ? 0 : static_cast<std::size_t>(n)));
        } else if (S_ISCHR(st.st_mode)) {
            char buf[128];
            std::snprintf(buf, sizeof buf, "%s w %u:%u %s", rel.c_str(), major(st.st_rdev), minor(st.st_rdev),
                          perm_string(static_cast<mode_t>(st.st_mode)).c_str());
            out.push_back(buf);
        } else {
            // Go's upperSnapshot reads the file where it walked it (a link is
            // never followed: the branch above took it).
            std::string content;
            std::ifstream in(it->path(), std::ios::binary);
            std::ostringstream buf;
            buf << in.rdbuf();
            content = buf.str();
            std::string via_fread;
            if (std::FILE *in = std::fopen(it->path().c_str(), "rb"); in != nullptr) {
                char chunk[4096];
                size_t read = 0;
                while ((read = std::fread(chunk, 1, sizeof chunk, in)) > 0) {
                    via_fread.append(chunk, read);
                }
                std::fclose(in);
            }
            std::fprintf(stderr, "DIAGS %zu %zu\n", content.size(), via_fread.size());
            std::fprintf(stderr, "DIAGUPPER content=");
            for (unsigned char c : content) {
                std::fprintf(stderr, "%02x", c);
            }
            std::fprintf(stderr, " rel=");
            for (unsigned char c : rel) {
                std::fprintf(stderr, "%02x", c);
            }
            std::fprintf(stderr, "\n");
            out.push_back(rel + " " + perm_string(static_cast<mode_t>(st.st_mode)) + " " + content);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// perm_string: os.FileMode.Perm().String(): "-rw-r--r--".
std::string perm_string(mode_t mode) {
    std::string out = S_ISDIR(mode) ? "d" : "-";
    const char *bits = "rwxrwxrwx";
    for (int i = 0; i < 9; ++i) {
        out.push_back((mode & (0400 >> i)) != 0 ? bits[i] : '-');
    }
    return out;
}

// canonicalJSON: the report without the object ids (the Go test's list).
std::string canonical_json(const ws::json::Value &report) {
    // Go re-marshals a map, whose keys encoding/json sorts; dump() keeps an
    // object's insertion order, so the keys are sorted here.
    static const std::set<std::string> ids = {"seconds", "base", "head_before", "head", "I", "I_tree",
                                              "W",        "W_tree", "T_tree", "index_tree", "shadow"};
    std::vector<std::pair<std::string, ws::json::Value>> kept;
    for (const auto &kv : report.object()) {
        if (ids.count(kv.first) == 0) {
            kept.emplace_back(kv.first, kv.second);
        }
    }
    std::sort(kept.begin(), kept.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return ws::json::Value::object(kept).dump();
}

// The report a successful restore of the fixture has, from what it wrote and
// touched (restoreReport): the ids the comparison drops stay empty.
ws::json::Value expected_report(std::map<std::string, std::string> modes,
                                std::vector<ws::json::Value> written, std::vector<ws::json::Value> touched,
                                bool resumed = false) {
    std::vector<std::pair<std::string, ws::json::Value>> mode_fields;
    for (auto &kv : modes) {
        mode_fields.emplace_back(kv.first, ws::json::Value::string(kv.second));
    }
    return ws::json::Value::object({
        {"mode", ws::json::Value::string("restore")},
        {"head_conflicts", ws::json::Value::strings({})},
        {"conflicts", ws::json::Value::strings({})},
        {"gitlinks", ws::json::Value::strings({})},
        {"resumed", ws::json::Value::boolean(resumed)},
        {"written", ws::json::Value::array(std::move(written))},
        {"deleted", ws::json::Value::array({})},
        {"skipped_gitlinks", ws::json::Value::array({})},
        {"deleted_build_outputs", ws::json::Value::array({})},
        {"deleted_build_bytes", ws::json::Value::integer(0)},
        {"dropped_same_as_new_lower", ws::json::Value::array({})},
        {"touched", ws::json::Value::array(std::move(touched))},
        {"modes", ws::json::Value::object(std::move(mode_fields))},
        {"shadow_taken", ws::json::Value::string("2026-01-01T00:00:00Z")},
    });
}

std::vector<ws::json::Value> strings(const std::vector<std::string> &v) {
    std::vector<ws::json::Value> out;
    for (const std::string &s : v) {
        out.push_back(ws::json::Value::string(s));
    }
    return out;
}

// ---- running the job (runRestoreGoFixture) -------------------------------

RestoreOutcome run_fixture(const ws::test::TempDir &dir, const Fixture &f) {
    Seed seed;
    if (!seed_fixture(dir, f, seed)) {
        return {};
    }
    seed.record.pending = ws::FolderPending{"restore", {}, seed.base, seed.old_base, {}};
    auto run = [&](int &code, std::string &out, std::string &err) {
        out.clear();
        err.clear();
        auto ran = ws::run_restore_job(seed.record, seed.old_base);
        if (!ran) {
            code = ran.error().status;
            err = ran.error().text;
            return;
        }
        code = 0;
        out = *ran;
    };
    if (f.rerun) {
        int code = 0;
        std::string out;
        std::string err;
        run(code, out, err);
        EXPECT_EQ(code, 0) << err;
    }
    int code = 0;
    std::string out;
    std::string err;
    run(code, out, err);
    // recordOutcome: the last stderr line with the fixture's directory made
    // relative, the report, the upper's tree and whether a plan exists.
    RestoreOutcome result;
    result.exit = code;
    std::string text = err;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    const auto nl = text.rfind('\n');
    text = nl == std::string::npos ? text : text.substr(nl + 1);
    for (std::size_t at = 0; (at = text.find(seed.d, at)) != std::string::npos; at += 3) {
        text.replace(at, seed.d.size(), "<d>");
    }
    result.stderr_text = text;
    if (code == 0) {
        auto parsed = ws::json::parse(out);
        EXPECT_TRUE(parsed) << out;
        if (parsed) {
            result.report = *parsed;
        }
    }
    result.upper = upper_snapshot(seed.upper);
    result.plan = fs::is_regular_file(fs::path(seed.record.store) / "rechain-plan/plan.json");
    return result;
}

// compare_outcome: every way GOT differs from WANT (compareOutcome).
void compare_outcome(const std::string &who, const RestoreOutcome &got, const RestoreOutcome &want) {
    ASSERT_EQ(got.exit, want.exit) << who << ": stderr " << got.stderr_text;
    ASSERT_EQ(got.stderr_text, want.stderr_text) << who;
    if (want.exit != 0) {
        return;
    }
    ASSERT_TRUE(got.report) << who;
    ASSERT_TRUE(want.report) << who;
    EXPECT_EQ(canonical_json(*got.report), canonical_json(*want.report)) << who << ": report differs";
    // M_tree: compared only where the fixture names the expected one.
    if (const ws::json::Value *want_m = want.report->field("M_tree"); want_m != nullptr) {
        const ws::json::Value *got_m = got.report->field("M_tree");
        EXPECT_NE(got_m, nullptr) << who << ": no M_tree";
        if (got_m != nullptr) {
            EXPECT_EQ(got_m->dump(), want_m->dump()) << who << ": M_tree (the merge ran from the wrong base)";
        }
    }
    ASSERT_EQ(got.upper.size(), want.upper.size()) << who << ": upper differs";
    for (std::size_t i = 0; i < std::min(got.upper.size(), want.upper.size()); ++i) {
        EXPECT_EQ(got.upper[i], want.upper[i]) << who << ": upper differs at " << i;
    }
    EXPECT_EQ(got.plan, want.plan) << who << ": plan written";
}

// ---- the fixtures (restoreFixtures) --------------------------------------

std::map<std::string, Fixture> fixtures() {
    const Files b = {{"a.txt", {"100644", "A\n"}},
                     {"bin/r.sh", {"100755", "echo\n"}},
                     {"sub/s.txt", {"100644", "S\n"}},
                     {"node", {"120000", "a.txt"}}};
    // The agent's working tree: a.txt edited, s.txt edited, u.txt untracked.
    const Files both = {{"a.txt", {"100644", "A2\n"}},
                        {"bin/r.sh", {"100755", "echo\n"}},
                        {"sub/s.txt", {"100644", "S2\n"}},
                        {"node", {"120000", "a.txt"}},
                        {"u.txt", {"100644", "U\n"}}};
    std::map<std::string, Fixture> out;
    {
        Fixture f;
        f.base = b;
        f.advance = {{"p.txt", {"100644", "P\n"}}};
        f.agent = {{"n.txt", {"100644", "N-agent\n"}}};
        f.record_base = "advance";
        f.shadow.w = {{"a.txt", {"100644", "A\n"}},
                      {"bin/r.sh", {"100755", "echo\n"}},
                      {"sub/s.txt", {"100644", "S\n"}},
                      {"node", {"120000", "a.txt"}},
                      {"n.txt", {"100644", "N-agent\n"}}};
        f.shadow.index = b;
        f.shadow.modes = {};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = ws::json::Value::object({
            {"mode", ws::json::Value::string("restore")},
            {"head_conflicts", ws::json::Value::array({})},
            {"conflicts", ws::json::Value::array({})},
            {"gitlinks", ws::json::Value::array({})},
            {"resumed", ws::json::Value::boolean(false)},
            {"written", ws::json::Value::array(strings({"n.txt"}))},
            {"deleted", ws::json::Value::array({})},
            {"skipped_gitlinks", ws::json::Value::array({})},
            {"deleted_build_outputs", ws::json::Value::array({})},
            {"deleted_build_bytes", ws::json::Value::integer(0)},
            {"dropped_same_as_new_lower", ws::json::Value::array({})},
            {"touched", ws::json::Value::array(strings({"n.txt"}))},
            {"modes", ws::json::Value::object({})},
            {"shadow_taken", ws::json::Value::string("2026-01-01T00:00:00Z")},
            // The merge of HEAD with the advance FROM the folder's own base:
            // both n.txt (the agent's) and p.txt survive. From the advance M
            // would hold p.txt alone -- a different tree.
            {"M_tree", ws::json::Value::string("fbc660d36c3395c9a3fbf01e638ecd69476a4e29")},
        });
        f.want.upper = {"n.txt -rw-r--r-- N-agent\n"};
        out["old-base-below-published"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.shadow.w = both;
        f.shadow.index = b;
        f.shadow.modes = {{"a.txt", "0600"}};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({{"a.txt", "0600"}}, strings({"a.txt", "sub/s.txt", "u.txt"}),
                                        strings({"a.txt", "sub/s.txt", "u.txt"}));
        f.want.upper = {"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"};
        out["edited-index-odd-mode"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.shadow.w = b;
        f.shadow.index = b;
        f.shadow.modes = {};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({}, {}, {});
        out["clean-working-tree"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.no_shadow_repo = true;
        f.shadow.w = b;
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 3;
        f.want.stderr_text = "folder_rechain: no shadow repository <d>/p/shadows/f.git";
        out["no-shadow-repository"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.upper = {{"keep", "100644", "K"}};
        f.shadow.w = {{"bin/r.sh", {"100755", "echo\n"}}, {"sub/s.txt", {"100644", "S\n"}}, {"node", {"120000", "a.txt"}}};
        f.shadow.index = b;
        f.shadow.modes = {};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = ws::json::Value::object({
            {"mode", ws::json::Value::string("restore")},
            {"head_conflicts", ws::json::Value::array({})},
            {"conflicts", ws::json::Value::array({})},
            {"gitlinks", ws::json::Value::array({})},
            {"resumed", ws::json::Value::boolean(false)},
            {"written", ws::json::Value::array({})},
            {"deleted", ws::json::Value::array(strings({"a.txt"}))},
            {"skipped_gitlinks", ws::json::Value::array({})},
            {"deleted_build_outputs", ws::json::Value::array({})},
            {"deleted_build_bytes", ws::json::Value::integer(0)},
            {"dropped_same_as_new_lower", ws::json::Value::array({})},
            {"touched", ws::json::Value::array(strings({"keep"}))},
            {"modes", ws::json::Value::object({})},
            {"shadow_taken", ws::json::Value::string("2026-01-01T00:00:00Z")},
        });
        f.want.upper = {"a.txt w 0:0 -rw-------", "keep -rw-r--r-- K"};
        out["deleted-from-shadow"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.rerun = true;
        f.shadow.w = both;
        f.shadow.index = b;
        f.shadow.modes = {{"a.txt", "0600"}};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({{"a.txt", "0600"}}, strings({"a.txt", "sub/s.txt", "u.txt"}),
                                        strings({"a.txt", "sub/s.txt", "u.txt"}), true);
        f.want.upper = {"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"};
        out["resumed-plan"] = f;
    }
    {
        // The Python's outcome is exit 1, plan written, "KeyError: 'modes'";
        // the port refuses the record before planning (goDiverges).
        Fixture f;
        f.base = b;
        f.modes_nil = true;
        f.shadow.w = b;
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 3;
        out["record-without-modes"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.break_shadow_ref = "absent";
        f.shadow.w = b;
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 3;
        f.want.stderr_text = "folder_rechain: no shadow ref refs/overlayfs-pipeline/shadow/f in <d>/p/shadows/f.git";
        out["shadow-ref-missing"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.upper = {{"sub", "120000", "../outside"}};
        f.shadow.w = {{"a.txt", {"100644", "A\n"}},
                      {"bin/r.sh", {"100755", "echo\n"}},
                      {"sub/x.txt", {"100644", "X\n"}},
                      {"node", {"120000", "a.txt"}}};
        f.shadow.index = b;
        f.shadow.modes = {};
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 2;
        f.want.upper = {"sub l ../outside"};
        f.want.stderr_text = "folder_rechain: refused <d>/store/upper/sub: a symlink; a service-side write never follows "
                              "a link the client placed (ruling F1)";
        out["upper-symlink-on-the-way"] = f;
    }
    return out;
}

} // namespace

TEST(FolderRestore, Differential) {
    const auto all = fixtures();
    ASSERT_EQ(all.size(), 9u);
    for (const auto &kv : all) {
        SCOPED_TRACE(kv.first);
        ws::test::TempDir dir;
        const RestoreOutcome got = run_fixture(dir, kv.second);
        if (kv.first == "record-without-modes") {
            // goDiverges: the port refuses the record (exit 3, a reason, no plan).
            EXPECT_EQ(got.exit, 3);
            EXPECT_FALSE(got.plan);
            EXPECT_EQ(got.stderr_text.rfind("folder_rechain: ", 0), 0u) << got.stderr_text;
            continue;
        }
        compare_outcome("cpp", got, kv.second.want);
    }
}

namespace {

std::vector<std::string> restore_points() {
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

// The fixture the kill points are measured on: writes two entries and deletes
// none, at a base and an old base that differ so the plan's steps all run.
Fixture kill_fixture() {
    const Files b = {{"a.txt", {"100644", "A\n"}}, {"sub/s.txt", {"100644", "S\n"}}};
    Fixture f;
    f.base = b;
    f.upper = {{"keep", "100644", "K"}};
    f.shadow.w = {{"a.txt", {"100644", "A2\n"}},
                  {"sub/s.txt", {"100644", "S2\n"}},
                  {"t.txt", {"100644", "T\n"}},
                  {"u.txt", {"100644", "U\n"}}};
    f.shadow.index = b;
    f.shadow.modes = {{"a.txt", "0600"}};
    f.shadow.taken = "2026-01-01T00:00:00Z";
    return f;
}

int exec_restore_child(const ws::test::TempDir &dir, const Seed &seed, const std::string &point) {
    write_file(fs::path(dir.path()) / "world.txt",
               "state=" + seed.d + "/state\nid=" + seed.record.id + "\nold_base=" + seed.old_base + "\n");
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!point.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point.c_str(), 1);
        }
        const char *argv[] = {WS_RESTORE_CHILD, "run", seed.d.c_str(), nullptr};
        ::execv(WS_RESTORE_CHILD, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return -WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}

} // namespace

TEST(FolderRestore, KillPointsConverge) {
    const auto points = restore_points();
    // The four the restore's two sites hold (journalpoints.go:76, :79).
    for (const char *wanted : {"folder-planned", "folder-applying", "folder-written", "folder-applied"}) {
        EXPECT_NE(std::find(points.begin(), points.end(), wanted), points.end()) << wanted;
    }
#if !defined(WS_TESTHOOKS)
    GTEST_SKIP() << "the release hook does not die; the testhooks build kills the child";
#endif
    // The clean run: the forward oracle.
    RestoreOutcome forward;
    {
        ws::test::TempDir dir;
        Seed seed;
        ASSERT_TRUE(seed_fixture(dir, kill_fixture(), seed));
        seed.record.pending = ws::FolderPending{"restore", {}, seed.base, seed.old_base, {}};
        ws::Layout layout;
        layout.state = seed.d + "/state";
        ASSERT_TRUE(ws::save_folder_record(layout, seed.record));
        ASSERT_EQ(exec_restore_child(dir, seed, ""), 0);
        forward.upper = upper_snapshot(seed.upper);
    }
    for (const char *point_text : {"folder-planned", "folder-applying", "folder-written", "folder-applied"}) {
        const std::string point = point_text;
        SCOPED_TRACE(point);
        ws::test::TempDir dir;
        Seed seed;
        ASSERT_TRUE(seed_fixture(dir, kill_fixture(), seed));
        ws::FolderRecord record = seed.record;
        record.pending = ws::FolderPending{"restore", {}, seed.base, seed.old_base, {}};
        ws::Layout layout;
        layout.state = seed.d + "/state";
        ASSERT_TRUE(ws::save_folder_record(layout, record));
        const int status = exec_restore_child(dir, seed, point);
        EXPECT_EQ(status, -SIGKILL) << point;
        // The next run reads the plan a kill after the rename left, and
        // finishes (idempotent).
        (void)ws::unmount_quiet(seed.record.store + "/scratch/view");
        (void)ws::unmount_quiet(seed.record.store + "/scratch/mnt");
        auto again = ws::run_restore_job(record, seed.old_base);
        ASSERT_TRUE(again) << (again ? "" : again.error().text);
        auto parsed = ws::json::parse(*again);
        ASSERT_TRUE(parsed) << *again;
        EXPECT_EQ(parsed->field("resumed")->dump(), point == "folder-planned" ? "false" : "true");
        EXPECT_EQ(upper_snapshot(seed.upper), forward.upper) << "the upper is the clean run's";
        EXPECT_FALSE(fs::exists(fs::path(seed.record.store) / "scratch/view"));
        EXPECT_FALSE(fs::exists(fs::path(seed.record.store) / "scratch/mnt"));
    }
}
