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
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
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

// slurp: the whole file at PATH: read into one buffer of its size, then one
// std::string of those exact bytes.
std::string slurp(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return {};
    }
    std::vector<char> buffer(static_cast<std::size_t>(st.st_size));
    std::size_t got = 0;
    while (got < buffer.size()) {
        const ssize_t n = ::read(fd, buffer.data() + got, buffer.size() - got);
        if (n <= 0) {
            break;
        }
        got += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return std::string(buffer.data(), got);
}

// mkstream: a fresh file path in the test process's temporary directory,
// for the child streams a caller holds on disk (the fixture's archive).
std::string mkstream(const char *name) {
    const char *tmp = std::getenv("TMPDIR");
    const std::string dir = tmp != nullptr && *tmp != '\0' ? std::string(tmp) : std::string("/tmp");
    return dir + "/wscore-restore-" + name + "-" + std::to_string(::getpid());
}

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
    // One read into a 4 KiB stack buffer per stream, appended whole: the way
    // ovl::sys and the engine read a child, never a byte-group grown at a
    // time.
    Run result;
    char chunk[4096];
    ssize_t n = 0;
    while ((n = ::read(spawned->stdout_read.as_raw_fd(), chunk, sizeof chunk)) > 0) {
        result.out.append(chunk, static_cast<std::size_t>(n));
    }
    while ((n = ::read(spawned->stderr_read.as_raw_fd(), chunk, sizeof chunk)) > 0) {
        result.err.append(chunk, static_cast<std::size_t>(n));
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
    // A string append, byte for byte: no stdio format, no stream, and no
    // conversion that can drop a byte.
    std::string bytes(data);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    ASSERT_GE(fd, 0) << path;
    std::size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        ASSERT_GT(n, 0) << path;
        off += static_cast<std::size_t>(n);
    }
    ASSERT_EQ(::close(fd), 0) << path;
    struct stat st {};
    ::stat(path.c_str(), &st);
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
    // M_tree where the fixture names the expected one ("" = not compared).
    std::string m_tree;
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
    const std::string tar_out_file = mkstream("tar");
    const std::string tar_cmd = "git --git-dir=" + canon + " archive " + lower_commit + " > " + tar_out_file;
    const Run tar = run_argv("/bin/sh", {"-c", tar_cmd}, {}, {});
    EXPECT_EQ(tar.code, 0) << rtrim(tar.err);
    const Run untar = run_argv("/bin/sh", {"-c", "tar -x -C " + lower + " -f " + tar_out_file}, {}, {});
    ::unlink(tar_out_file.c_str());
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

// want_upper: the expected lines (the fixture's want.upper).
std::vector<std::string> want_upper(const std::vector<std::string> &lines) { return lines; }

// walk_upper: every path below ROOT (no . or ..), depth first, through
// opendir/readdir: a path the C++ filesystem API builds comes back as an
// empty std::string elsewhere in this translation unit (measured), a path
// this function assembles byte by byte does not.
std::vector<std::string> walk_upper(const std::string &root) {
    std::vector<std::string> paths;
    std::vector<std::pair<std::string, std::string>> stack; // (absolute, relative)
    stack.emplace_back(root, std::string());
    while (!stack.empty()) {
        const auto [dir, rel] = stack.back();
        stack.pop_back();
        DIR *handle = ::opendir(dir.c_str());
        if (handle == nullptr) {
            ADD_FAILURE() << "opendir " << dir << ": " << std::strerror(errno);
            continue;
        }
        std::vector<std::string> names;
        while (const dirent *entry = ::readdir(handle)) {
            const std::string name = entry->d_name;
            if (name == "." || name == "..") {
                continue;
            }
            names.push_back(name);
        }
        ::closedir(handle);
        std::sort(names.begin(), names.end());
        for (const std::string &name : names) {
            std::string child = dir;
            child += '/';
            child += name;
            std::string child_rel = rel;
            if (!child_rel.empty()) {
                child_rel += '/';
            }
            child_rel += name;
            paths.push_back(child_rel);
            struct stat st {};
            if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                stack.emplace_back(child, child_rel);
            }
        }
    }
    return paths;
}

// upperSnapshot: every file, link and directory of UPPER, relative, sorted,
// as "path mode content" (a link: its target; a directory: "d").
std::vector<std::string> upper_snapshot(const std::string &upper) {
    std::vector<std::string> out;
    for (const std::string &rel : walk_upper(upper)) {
        std::string path = upper;
        path += '/';
        path += rel;
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            continue;
        }
        std::string line = rel;
        if (S_ISDIR(st.st_mode)) {
            line += " d";
        } else if (S_ISLNK(st.st_mode)) {
            char target[4096] = {};
            const ssize_t n = ::readlink(path.c_str(), target, sizeof target - 1);
            line += " l ";
            if (n > 0) {
                line.append(target, static_cast<std::size_t>(n));
            }
        } else if (S_ISCHR(st.st_mode)) {
            line += " w ";
            line += std::to_string(major(st.st_rdev));
            line += ':';
            line += std::to_string(minor(st.st_rdev));
            line += ' ';
            line += perm_string(static_cast<mode_t>(st.st_mode));
        } else {
            line += ' ';
            line += perm_string(static_cast<mode_t>(st.st_mode));
            line += ' ';
            const std::string content(slurp(path));
            line += content;
        }
        out.push_back(std::move(line));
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


// The report a successful restore of the fixture has, from what it wrote and
// touched (restoreReport): the ids the comparison drops stay empty.
std::vector<ws::json::Value> list_of(const std::vector<std::string> &items) {
    std::vector<ws::json::Value> out;
    for (const std::string &item : items) {
        out.push_back(ws::json::Value::string(item));
    }
    return out;
}

// expected_report: the report restoreReport builds from what a fixture fixes
// (its modes, written and touched, deleted, resumed): the object ids are the
// fields canonical_json drops.
ws::json::Value expected_report(std::map<std::string, std::string> modes, std::vector<std::string> written,
                                std::vector<std::string> touched, bool resumed = false,
                                std::vector<std::string> deleted = {}) {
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
        {"written", ws::json::Value::array(list_of(written))},
        {"deleted", ws::json::Value::array(list_of(deleted))},
        {"skipped_gitlinks", ws::json::Value::strings({})},
        {"deleted_build_outputs", ws::json::Value::strings({})},
        {"deleted_build_bytes", ws::json::Value::integer(0)},
        {"dropped_same_as_new_lower", ws::json::Value::strings({})},
        {"touched", ws::json::Value::array(list_of(touched))},
        {"modes", ws::json::Value::object(std::move(mode_fields))},
        {"shadow_taken", ws::json::Value::string("2026-01-01T00:00:00Z")},
    });
}

// strip_m: the report without M_tree, the field the Go test compares alone.
std::string strip_m(const ws::json::Value &report) {
    std::vector<std::pair<std::string, ws::json::Value>> kept;
    for (const auto &kv : report.object()) {
        if (kv.first != "M_tree") {
            kept.emplace_back(kv.first, kv.second);
        }
    }
    std::sort(kept.begin(), kept.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    // canonicalJSON's ids: no two runs (or two implementations) share them.
    static const std::set<std::string> ids = {"seconds", "base", "head_before", "head", "I", "I_tree",
                                              "W",        "W_tree", "T_tree", "index_tree", "shadow"};
    std::vector<std::pair<std::string, ws::json::Value>> small;
    for (auto &kv : kept) {
        if (ids.count(kv.first) == 0) {
            small.push_back(std::move(kv));
        }
    }
    return ws::json::Value::object(std::move(small)).dump();
}



// ---- running the job (runRestoreGoFixture) -------------------------------

RestoreOutcome run_fixture(const ws::test::TempDir &dir, const Fixture &f) {
    Seed seed;
    if (!seed_fixture(dir, f, seed)) {
        return {};
    }
    seed.record.pending = ws::FolderPending{"restore", {}, seed.base, seed.old_base, {}};
    // PROBE (temporary): find how the folder repo resolves HEAD on a rerun.
    auto probe_git = [&](const std::string &gd, const std::vector<std::string> &args) {
        auto ran = ovl::sys::spawn_piped("git", [&] {
            std::vector<std::string> a = {"--git-dir=" + gd};
            a.insert(a.end(), args.begin(), args.end());
            return a;
        }(), {{"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_SYSTEM", "/dev/null"}}, "/");
        if (!ran) {
            return std::string("spawn-failed");
        }
        std::string out;
        char chunk[4096];
        ssize_t n = 0;
        while ((n = ::read(ran->stdout_read.as_raw_fd(), chunk, sizeof chunk)) > 0) {
            out.append(chunk, static_cast<std::size_t>(n));
        }
        while ((n = ::read(ran->stderr_read.as_raw_fd(), chunk, sizeof chunk)) > 0) {
            out.append(chunk, static_cast<std::size_t>(n));
        }
        auto waited = ovl::sys::wait(ran->pid);
        return std::to_string(waited ? *waited : -1) + " " + rtrim(out);
    };
    auto run = [&](int &code, std::string &out, std::string &err) {
        out.clear();
        err.clear();
        if (f.rerun) {
            const std::string repo = seed.record.git->repo;
            fprintf(stderr, "PROBE before repo cat-file HEAD: %s\n", probe_git(repo, {"cat-file", "-t", "HEAD"}).c_str());
            fprintf(stderr, "PROBE before repo rev-parse HEAD: %s\n", probe_git(repo, {"rev-parse", "HEAD"}).c_str());
            fprintf(stderr, "PROBE canonical cat-file HEAD: %s\n", probe_git(seed.record.git->canonical, {"cat-file", "-t", "HEAD"}).c_str());
        }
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
    if (f.rerun) {
        // PROBE (temporary): the view's and the folder repo's state after the run.
        const std::string view = seed.d + "/p/gitviews/f.git";
        for (const char *dir : {"/p/gitviews/f.git", "/p/folders/f.git"}) {
            const std::string base = seed.d + dir;
            fprintf(stderr, "PROBE dir=%s\n", base.c_str());
            for (const std::string &line : walk_upper(base)) {
                fprintf(stderr, "PROBE   %s\n", line.c_str());
            }
            fprintf(stderr, "PROBE refs: [%s]\n", slurp(base + "/refs/overlayfs-pipeline/shadow/f").c_str());
            fprintf(stderr, "PROBE HEAD: [%s]\n", slurp(base + "/HEAD").c_str());
            fprintf(stderr, "PROBE alternates: [%s]\n", slurp(base + "/objects/info/alternates").c_str());
        }
        (void)view;
    }
    return result;
}


// compare_outcome: every way GOT differs from WANT (compareOutcome).
void compare_outcome(const std::string &who, const RestoreOutcome &got, const RestoreOutcome &want) {
    ASSERT_EQ(got.exit, want.exit) << who << ": stderr " << got.stderr_text;
    ASSERT_TRUE(got.stderr_text == want.stderr_text) << who;
    if (want.exit != 0) {
        return;
    }
    ASSERT_TRUE(got.report) << who;
    ASSERT_TRUE(want.report) << who;
    // M_tree is compared apart (only where the fixture names one), as the Go
    // test's own M_tree check does.
    EXPECT_TRUE(strip_m(*got.report) == strip_m(*want.report)) << who << ": report differs";
    if (!want.m_tree.empty()) {
        const ws::json::Value *got_m = got.report->field("M_tree");
        EXPECT_NE(got_m, nullptr) << who << ": no M_tree";
        if (got_m != nullptr) {
            EXPECT_TRUE(got_m->str() == want.m_tree) << who << ": M_tree (the merge ran from the wrong base)";
        }
    }
    // Go compares strings.Join(upper, newline).
    // Go compares strings.Join(upper, "\n"); the elements are compared first,
    // so a difference is named by its line.
    ASSERT_TRUE(got.upper.size() == want.upper.size()) << who << ": upper differs";
    std::string joined_got, joined_want;
    for (std::size_t i = 0; i < got.upper.size(); ++i) {
        EXPECT_TRUE(got.upper[i] == want.upper[i]) << who << ": upper differs at " << i;
        joined_got += got.upper[i];
        joined_want += want.upper[i];
    }
    EXPECT_TRUE(joined_got == joined_want) << who << ": upper differs";
    EXPECT_EQ(got.plan, want.plan) << who << ": plan written";
}

// ---- the fixtures (restoreFixtures) --------------------------------------

std::map<std::string, Fixture> fixtures() {
    Files b, both;
    b["a.txt"] = {"100644", "A\n"};
    b["bin/r.sh"] = {"100755", "echo\n"};
    b["sub/s.txt"] = {"100644", "S\n"};
    b["node"] = {"120000", "a.txt"};
    // The agent's working tree: a.txt edited, s.txt edited, u.txt untracked.
    both["a.txt"] = {"100644", "A2\n"};
    both["bin/r.sh"] = {"100755", "echo\n"};
    both["sub/s.txt"] = {"100644", "S2\n"};
    both["node"] = {"120000", "a.txt"};
    both["u.txt"] = {"100644", "U\n"};
    std::map<std::string, Fixture> out;
    {
        // old-base-below-published: the published line moved past the folder's
        // old base; the agent committed n.txt and the advance added p.txt.
        // Merging the agent's HEAD with the advance FROM the folder's own base
        // keeps BOTH (and is conflict-free, so M is deterministic).
        Fixture f;
        f.base = b;
        f.advance["p.txt"] = {"100644", "P\n"};
        f.agent["n.txt"] = {"100644", "N-agent\n"};
        f.record_base = "advance";
        f.shadow.w["a.txt"] = {"100644", "A\n"};
        f.shadow.w["bin/r.sh"] = {"100755", "echo\n"};
        f.shadow.w["sub/s.txt"] = {"100644", "S\n"};
        f.shadow.w["node"] = {"120000", "a.txt"};
        f.shadow.w["n.txt"] = {"100644", "N-agent\n"};
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({}, {"n.txt"}, {"n.txt"});
        // The merge of HEAD with the advance FROM the folder's own base:
        // compared on its own (the Go fixtures name one there only).
        f.want.m_tree = "fbc660d36c3395c9a3fbf01e638ecd69476a4e29";

        f.want.upper = want_upper({"n.txt -rw-r--r-- N-agent"});
        out["old-base-below-published"] = f;
    }
    {
        Fixture f;
        f.base = b;
        f.shadow.w = both;
        f.shadow.index = b;
        f.shadow.modes["a.txt"] = "0600";
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({{"a.txt", "0600"}}, {"a.txt", "sub/s.txt", "u.txt"}, {"a.txt", "sub/s.txt", "u.txt"});
        f.want.upper = want_upper({"a.txt -rw------- A2", "sub d", "sub/s.txt -rw-r--r-- S2", "u.txt -rw-r--r-- U"});
        out["edited-index-odd-mode"] = f;
    }
    {
        // The shadow's working tree equal to the base: nothing written or
        // touched, the plan still made.
        Fixture f;
        f.base = b;
        f.shadow.w = b;
        f.shadow.index = b;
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
        // A path the base has and the shadow's tree lacks: deleted, a 0/0
        // whiteout written for it, and listed in deleted.
        Fixture f;
        f.base = b;
        f.upper = {{"keep", "100644", "K"}};
        f.shadow.w["bin/r.sh"] = {"100755", "echo\n"};
        f.shadow.w["sub/s.txt"] = {"100644", "S\n"};
        f.shadow.w["node"] = {"120000", "a.txt"};
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({}, {}, {"keep"}, false, {"a.txt"});
        f.want.upper = want_upper({"a.txt w 0:0 -rw-------", "keep -rw-r--r-- K"});
        out["deleted-from-shadow"] = f;
    }
    {
        // A second run reads the plan the first wrote and resumes it.
        Fixture f;
        f.base = b;
        f.rerun = true;
        f.shadow.w = both;
        f.shadow.index = b;
        f.shadow.modes["a.txt"] = "0600";
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({{"a.txt", "0600"}}, {"a.txt", "sub/s.txt", "u.txt"}, {"a.txt", "sub/s.txt", "u.txt"}, true);
        f.want.upper = want_upper({"a.txt -rw------- A2", "sub d", "sub/s.txt -rw-r--r-- S2", "u.txt -rw-r--r-- U"});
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
        // A symlink in the upper on the way to a path the plan writes: refused
        // before anything is written, no plan.
        Fixture f;
        f.base = b;
        f.upper = {{"sub", "120000", "../outside"}};
        f.shadow.w["a.txt"] = {"100644", "A\n"};
        f.shadow.w["bin/r.sh"] = {"100755", "echo\n"};
        f.shadow.w["sub/x.txt"] = {"100644", "X\n"};
        f.shadow.w["node"] = {"120000", "a.txt"};
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 2;
        f.want.upper = want_upper({"sub l ../outside"});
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
        // PROBE (temporary): the upper and the report, line by line.
        fprintf(stderr, "PROBE case=%s exit=%d stderr=%s\n", kv.first.c_str(), got.exit, got.stderr_text.c_str());
        for (const std::string &line : got.upper) {
            fprintf(stderr, "PROBE got-upper=[%s]\n", line.c_str());
        }
        for (const std::string &line : kv.second.want.upper) {
            fprintf(stderr, "PROBE want-upper=[%s]\n", line.c_str());
        }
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
    f.upper = {{"keep", "100644", std::string("K")}};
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
