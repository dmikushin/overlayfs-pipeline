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
// KillPointsConverge drives the real restore job and recovery through the
// existing lifecycle child. Go owns all four folder-rechain points in
// runRestoreGoWith/applyRestore (journalpoints.go:76,79); a SIGKILL at each
// must converge through the next recovery pass.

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

#include "core/folder_lifecycle.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_restore.hpp"
#include "core/folder_tick.hpp"
#include "core/journal_folder.hpp"
#include "core/journal_points.hpp"
#include "core/json_go.hpp"
#include "support.hpp"
#include "sys/process.hpp"


#ifndef WS_LIFECYCLE_CHILD
#error "WS_LIFECYCLE_CHILD"
#endif

namespace {
namespace fs = std::filesystem;

// ---- a shell-free child runner (git, tar) --------------------------------
//
// The Go test shells out for git and tar; a C++ test cannot assume a shell
// pattern's quoting, so the runners here take argv and a byte string to pipe
// in and return exit status, stdout and stderr.

struct GitRun {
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

GitRun run_argv(const std::string &program, const std::vector<std::string> &args, std::string_view input,
             const std::vector<std::pair<std::string, std::string>> &env) {
    auto spawned = ovl::sys::spawn_piped(program, args, env, "/");
    if (!spawned) {
        ADD_FAILURE() << "spawn " << program << ": " << std::strerror(spawned.error());
        return GitRun{-1, {}, {}};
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
    GitRun result;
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
    const GitRun ran = run_argv("git", full, {}, env);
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
        const GitRun blob = run_argv("git", {"--git-dir=" + gitdir, "hash-object", "-w", "--stdin"}, kv.second.second, env);
        if (blob.code != 0) {
            ADD_FAILURE() << "hash-object " << kv.first << ": " << rtrim(blob.err);
            return {};
        }
        const GitRun added = run_argv("git",
                                   {"--git-dir=" + gitdir, "update-index", "--add", "--cacheinfo", kv.second.first,
                                    rtrim(blob.out), kv.first},
                                   {}, env);
        if (added.code != 0) {
            ADD_FAILURE() << "update-index " << kv.first << ": " << rtrim(added.err);
            return {};
        }
    }
    const GitRun tree = run_argv("git", {"--git-dir=" + gitdir, "write-tree"}, {}, env);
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
    const GitRun ran = run_argv("git", args, {}, env);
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

// restoreOutcome: the Go struct's fields, the report as Go holds it. UPPER is
// the upper's snapshot when the fixture names no expected one (a run's upper
// is a property of the run, not of the fixture: the Go struct has no upper
// field, and here the recording run's snapshot fills the same slot).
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
    const GitRun tar = run_argv("/bin/sh", {"-c", tar_cmd}, {}, {});
    EXPECT_EQ(tar.code, 0) << rtrim(tar.err);
    const GitRun untar = run_argv("/bin/sh", {"-c", "tar -x -C " + lower + " -f " + tar_out_file}, {}, {});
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

// want_upper: the expected lines (the fixture's want.upper). A file's content
// IS its trailing newline, as the Go literals carry it ("u.txt -rw-r--r-- U\n"),
// so the want is the file's bytes and nothing here trims them.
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
        // runRestoreGoFixture runs the job twice and keeps the second run's
        // outcome: the first writes the plan, the second resumes it.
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

        f.want.upper = want_upper({"n.txt -rw-r--r-- N-agent\n"});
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
        f.want.upper = want_upper({"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"});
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
        // A second run reads the plan the first wrote and resumes it: every
        // entry repeats and resumed = true. The first run planned against the
        // empty upper, so its plan holds the three files the second writes
        // (measured: Go on main, written and touched 3).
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
        f.want.upper = want_upper({"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"});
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
    {
        // A blob's own leading and trailing whitespace is content, and a
        // restore writes it back byte for byte. Go's restoreRunner.git returns
        // cmd.Output() untrimmed; a trimmed read wrote "A2\n" as "A2" (this
        // case fails on commit d3e60a8 and passes on the raw read). The wants
        // are the blob bytes, as Go's upperSnapshot reads the files: no Go
        // fixture has whitespace at a blob's edge, so this case is the C++
        // port's own.
        Fixture f;
        f.base = b;
        f.shadow.w = both;
        f.shadow.w["sub/s.txt"] = {"100644", "  lead and trail  \n"};
        f.shadow.w["ws.txt"] = {"100644", "\n\n  A2  \n\n"};
        f.shadow.w["node"] = {"120000", "a.txt"};
        f.shadow.index = b;
        f.shadow.taken = "2026-01-01T00:00:00Z";
        f.want.exit = 0;
        f.want.plan = true;
        f.want.report = expected_report({}, {"a.txt", "sub/s.txt", "u.txt", "ws.txt"},
                                        {"a.txt", "sub/s.txt", "u.txt", "ws.txt"});
        f.want.upper = want_upper({"a.txt -rw-r--r-- A2\n", "sub d", "sub/s.txt -rw-r--r--   lead and trail  \n",
                                   "u.txt -rw-r--r-- U\n", "ws.txt -rw-r--r-- \n\n  A2  \n\n"});
        out["blob-whitespace"] = f;
    }
    return out;
}

} // namespace

// ---- the differential (TestFolderRestoreDifferential) ---------------------

// goDiverges: the fixtures whose Go outcome is expected to differ from the
// Python's, and why (folder_restore_diff_test.go's map). A port writes no
// plan and exits 3 with a reason; the Python crashed in apply after planning.
const std::set<std::string> kGoDiverges = {"record-without-modes"};

TEST(FolderRestore, Differential) {
    const auto all = fixtures();
    // Go's nine (folder_restore_diff_test.go restoreFixtures), plus this
    // port's own blob-whitespace case: a want at a blob's edge no Go fixture
    // carries.
    ASSERT_EQ(all.size(), 10u);
    int replayed = 0;
    for (const auto &kv : all) {
        SCOPED_TRACE(kv.first);
        ws::test::TempDir dir;
        const RestoreOutcome got = run_fixture(dir, kv.second);
        if (kGoDiverges.count(kv.first) != 0) {
            // goDiverges: exit 3, a reason, no plan.
            EXPECT_EQ(got.exit, 3);
            EXPECT_FALSE(got.plan);
            EXPECT_EQ(got.stderr_text.rfind("folder_rechain: ", 0), 0u) << got.stderr_text;
            ++replayed;
            continue;
        }
        // The two ways the C++ harness is stricter than Go's, stated as the
        // Go comparison does not run them on this side:
        //  - the upper: Go's want struct has no upper field and compares
        //    strings.Join(got.Upper, "\n") with strings.Join(nil, "\n") = "";
        //    here UPPER is the recording run's snapshot, so an empty upper
        //    (clean-working-tree) and a non-empty one (upper-symlink-on-the-way,
        //    refused before any write) still compare exactly;
        //  - report[deleted]: expected_report({}, {}, ..., deleted) puts it
        //    inside restoreReport's field list, while Go's fixture code sets
        //    r["deleted"] after the call, so Go's own comparison re-marshals
        //    got's ["a.txt"] and want's [] as the same value and cannot see it
        //    (measured: the Go test passes on main). Here the fixture's deleted
        //    is compared, spelled out after the recipe where Go's fixture
        //    would set it.
        compare_outcome("cpp", got, kv.second.want);
        if (!kGoDiverges.count(kv.first)) {
            ++replayed;
        }
    }
    // A floor against a silent skip: every fixture that compares equal, and
    // the one divergence the Go test names. Nine are Go's; blob-whitespace is
    // the one this port adds.
    EXPECT_EQ(replayed, 10);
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

// restore_kill_fixture: a base and an old base that differ (the published line
// moved past the folder's old base), an agent commit on HEAD, and a working
// tree that edits, adds and deletes. The plan's entries are a write, a
// delete and an untouched path at once, so a kill at every point of the apply
// leaves a different upper depending on where it struck.
Fixture restore_kill_fixture() {
    const Files b = {{"a.txt", {"100644", "A\n"}}, {"gone.txt", {"100644", "G\n"}}, {"same.txt", {"100644", "S\n"}}};
    Fixture f;
    f.base = b;
    f.advance["p.txt"] = {"100644", "P\n"};
    // The working tree edits a.txt, deletes gone.txt and adds n.txt. The
    // agent's commit is on the base (a.txt as the base has it), so the plan's
    // entries over the advance are a.txt and n.txt written, gone.txt deleted.
    f.agent["n.txt"] = {"100644", "N-agent\n"};
    f.record_base = "advance";
    f.shadow.w = {{"a.txt", {"100644", "A2\n"}}, {"same.txt", {"100644", "S\n"}}, {"n.txt", {"100644", "N-agent\n"}}};
    f.shadow.index = b;
    f.shadow.modes = {{"a.txt", "0600"}};
    f.shadow.taken = "2026-01-01T00:00:00Z";
    return f;
}

// seed_kill_fixture: the fixture seeded, its record saved under STATE and
// pending a restore -- what folderRestoreJob leaves before the job runs. The
// pending names the advance as the new base and the folder's own base as
// old_base, and the shadow record's base is the advance: both values a
// restore keeps apart.
Seed seed_kill_fixture(const ws::test::TempDir &dir) {
    Seed seed;
    if (!seed_fixture(dir, restore_kill_fixture(), seed)) {
        return seed;
    }
    seed.record.pending = ws::FolderPending{"restore", {}, seed.base, seed.old_base, {}};
    ws::Layout layout;
    layout.state = seed.d + "/state";
    fs::create_directories(seed.d + "/state/folders");
    if (!ws::save_folder_record(layout, seed.record)) {
        ADD_FAILURE() << "save_folder_record under " << seed.d << "/state";
        return Seed{};
    }
    return seed;
}

// exec_child: the restore job (or its recovery) in a fresh process, so the
// kill hook reads THAT process's environment. Empty POINT runs without a kill.
int exec_child(const Seed &seed, const std::string &command, const std::string &point) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!point.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point.c_str(), 1);
        }
        const char *argv[] = {WS_LIFECYCLE_CHILD, command.c_str(), seed.d.c_str(), nullptr};
        ::execv(WS_LIFECYCLE_CHILD, const_cast<char **>(argv));
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFSIGNALED(status)) {
        return -WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}

// capture_child: exec_child's status and its stdout (the job's report).
std::pair<int, std::string> capture_child(const Seed &seed, const std::string &command, const std::string &point) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        ADD_FAILURE() << "pipe2: " << std::strerror(errno);
        return {-1, {}};
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(fds[0]);
        if (::dup2(fds[1], STDOUT_FILENO) < 0) {
            ::_exit(126);
        }
        ::close(fds[1]);
        if (!point.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point.c_str(), 1);
        }
        const char *argv[] = {WS_LIFECYCLE_CHILD, command.c_str(), seed.d.c_str(), nullptr};
        ::execv(WS_LIFECYCLE_CHILD, const_cast<char **>(argv));
        ::_exit(127);
    }
    ::close(fds[1]);
    std::string out;
    char chunk[4096];
    ssize_t n = 0;
    while ((n = ::read(fds[0], chunk, sizeof chunk)) > 0) {
        out.append(chunk, static_cast<std::size_t>(n));
    }
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    const int code = WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
    return {code, out};
}

// run_git_dir: git on GITDIR with the fixtures' environment (no global or
// system config).
GitRun run_git_dir(const std::string &gitdir, const std::vector<std::string> &args) {
    std::vector<std::string> full = {"--git-dir=" + gitdir};
    full.insert(full.end(), args.begin(), args.end());
    return run_argv("git", full, {},
                    {{"GIT_CONFIG_GLOBAL", "/dev/null"}, {"GIT_CONFIG_SYSTEM", "/dev/null"}});
}

ws::Layout layout_of(const Seed &seed) {
    ws::Layout layout;
    layout.state = seed.d + "/state";
    return layout;
}

std::string plan_path(const Seed &seed) {
    return seed.record.store + "/rechain-plan/plan.json";
}

std::optional<ws::json::Value> read_report(const std::string &out) {
    auto parsed = ws::json::parse(out);
    return parsed ? std::optional<ws::json::Value>(*parsed) : std::nullopt;
}

} // namespace
// A TEST must sit in the global namespace, so the helpers stay above and the
// two cases below it.

// The restore's four kill points, each held by a literal at one call site:
// folder-planned in run_restore (the restore's runRestoreGoWith,
// journalpoints.go:76), and folder-applying, folder-written, folder-applied
// in apply_restore (applyRestore, journalpoints.go:79). A job SIGKILLed at
// each is finished by the next daemon start, which runs the folder pass's
// recoverRestore (core/folder_tick.cpp folder_tick_one -> recover_restore ->
// restore_lost); its rerun reads the plan and reaches the clean run's upper.
// The clean run is the forward oracle. What the fixture cannot show -- a store
// loss resolved to a finished, restored folder -- is stated where the record
// is compared: the store's upper is gone here, as a store loss is, so the
// recovery's rerun applies the plan and then reports the folder lost.
TEST(FolderRestore, KillPointsConverge) {
    const auto points = restore_points();
    // The four the restore's two sites hold (journalpoints.go:76, :79).
    for (const char *wanted : {"folder-planned", "folder-applying", "folder-written", "folder-applied"}) {
        ASSERT_NE(std::find(points.begin(), points.end(), wanted), points.end()) << wanted;
    }
#if !defined(WS_TESTHOOKS)
    GTEST_SKIP() << "the release hook does not die; the testhooks build kills the child";
#endif
    // The clean run: the forward oracle. Its upper is what the folder must
    // hold, and its report names the entries the plan applies (a.txt and
    // n.txt written, gone.txt deleted), which the killed runs below check
    // against.
    ws::json::Value forward_report;
    std::vector<std::string> forward_upper;
    {
        ws::test::TempDir dir;
        const Seed seed = seed_kill_fixture(dir);
        ASSERT_FALSE(seed.d.empty()) << "the fixture seeded";
        const auto [status, out] = capture_child(seed, "restore-run", "");
        ASSERT_EQ(status, 0) << out;
        auto report = read_report(out);
        ASSERT_TRUE(report) << out;
        forward_report = *report;
        forward_upper = upper_snapshot(seed.upper);
        ASSERT_NE(forward_report.field("written"), nullptr);
        ASSERT_NE(forward_report.field("deleted"), nullptr);
        // The plan's entries: a.txt and n.txt written, gone.txt deleted.
        EXPECT_TRUE(forward_report.field("written")->dump() == "[\"a.txt\",\"n.txt\"]")
            << forward_report.field("written")->dump();
        EXPECT_TRUE(forward_report.field("deleted")->dump() == "[\"gone.txt\"]")
            << forward_report.field("deleted")->dump();
    }
    for (const char *point_text : {"folder-planned", "folder-applying", "folder-written", "folder-applied"}) {
        const std::string point = point_text;
        SCOPED_TRACE(point);
        ws::test::TempDir dir;
        const Seed seed = seed_kill_fixture(dir);
        ASSERT_FALSE(seed.d.empty()) << "the fixture seeded";
        EXPECT_EQ(exec_child(seed, "restore-run", point), -SIGKILL) << point;
        // What the kill left: the plan is renamed into place before any write,
        // so it exists at every point; the upper carries the entries written
        // before the kill and nothing at folder-planned.
        EXPECT_TRUE(fs::is_regular_file(plan_path(seed))) << point << ": the plan precedes the write";
        if (point == "folder-planned") {
            EXPECT_TRUE(upper_snapshot(seed.upper).empty()) << point << ": nothing written before the plan";
        } else {
            EXPECT_FALSE(upper_snapshot(seed.upper).empty()) << point << ": the plan was applied before the kill";
        }
        // The next daemon start finishes the restore from the plan.
        const auto [status, out] = capture_child(seed, "restore-recover", "");
        ASSERT_EQ(status, 0) << out;
        // The upper converges on the clean run's, file for file.
        EXPECT_TRUE(upper_snapshot(seed.upper) == forward_upper) << point << ": the upper is the clean run's";
        // The record: the rerun has applied the plan, and the store loss is
        // not resolved in this fixture (the store's upper is gone, which
        // restore_lost reports as lost without writing a plan or clearing the
        // pending), so the record keeps its pending and the lost report. The
        // finished form -- restored, no journal, plan gone -- is what
        // FolderShadow.Restore*KillConverges and the acceptance driver
        // (tests/folder_acceptance.py restorekill, against a live store) cover,
        // not this fixture: the full upper the killed apply left matches the
        // rerun, and the two cannot be told apart without the agent's view.
        auto record = ws::load_folder_record(layout_of(seed), "f");
        ASSERT_TRUE(record) << point << ": the record loads";
        EXPECT_FALSE(fs::exists(seed.d + "/state/folders/f.restore")) << point << ": no journal is left behind";
        // The plan the killed run left stays in the store (restore_lost's
        // finish path removes it; the lost path leaves it), and the rerun's
        // commits reached the shadow repository (keepPlanObjects), which the
        // view's and the folder's repository's alternates name. The plan's
        // head and its new base resolve there -- the state the view carries
        // forward.
        {
            auto doc = ws::json::parse(slurp(plan_path(seed)));
            ASSERT_TRUE(doc) << point << ": the plan parses";
            for (const char *field : {"head", "base"}) {
                const ws::json::Value *value = doc->field(field);
                ASSERT_NE(value, nullptr) << point << ": the plan has " << field;
                const GitRun in_shadow = run_git_dir(seed.d + "/p/shadows/f.git", {"cat-file", "-t", value->str()});
                EXPECT_EQ(in_shadow.code, 0) << point << ": the plan's " << field << " reached the shadow repository: "
                                             << rtrim(in_shadow.err);
            }
        }
    }
}

TEST(FolderRestore, RecoveryLogsMatchGo) {
    const auto run_case = [](bool restored, const std::string &expected,
                             const std::vector<std::pair<std::string, std::string>> &expected_attrs) {
        ws::test::TempDir dir;
        ws::Layout layout;
        layout.state = dir("state");
        std::filesystem::create_directories(layout.state + "/folders");
        ws::FolderRecord record;
        record.id = "f";
        record.project = "p";
        // An overlay folder's finish mounts it through its unit, which this
        // fixture cannot: tests/record_overlay_snapshot.py has that case.
        record.kind = restored ? "git" : "overlay";
        if (restored) {
            record.git = ws::FolderGit{};
        }
        record.store = dir("store");
        ASSERT_TRUE(ws::save_folder_record(layout, record));
        ws::FolderRestoreJournal journal;
        journal.why = "upper gone";
        if (restored) {
            ws::FolderRestored done;
            done.at = "2026-01-01T00:00:00Z";
            done.shadow = std::string(40, 'a');
            done.shadow_taken = "2026-01-01T00:00:00Z";
            done.base = std::string(40, 'b');
            done.head = std::string(40, 'c');
            journal.restored = done;
        }
        ASSERT_TRUE(ws::write_folder_restore_journal(layout, "f", journal));
        ws::LifecycleWorld world;
        world.layout = layout;
        std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> logs;
        world.info_log = [&](std::string_view message,
                             const std::vector<std::pair<std::string, std::string>> &attrs) {
            logs.emplace_back(std::string(message), attrs);
        };
        auto ran = ws::recover_folder_restore(world, "f");
        ASSERT_TRUE(ran) << ran.error().to_string();
        ASSERT_EQ(logs.size(), 1u);
        EXPECT_EQ(logs[0].first, expected);
        EXPECT_EQ(logs[0].second, expected_attrs);
    };
    run_case(true, "folder restore recovered: finished from its journal", {{"folder", "f"}});
    run_case(false, "folder restore recovered: run again", {{"folder", "f"}, {"store", "upper gone"}});
}
