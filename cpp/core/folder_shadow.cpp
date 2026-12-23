// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder shadow. The commit, the refs and the git argv are the Go job's
// (folder_rechain_go.go takeShadow / runShadowGo, folder_shadow.go
// folderShadowJob). The git view comes from folder_repo and the masked mount
// from folder_overlay / folder_rechain.

#include "core/folder_shadow.hpp"

#include "core/folder_gitstate.hpp"
#include "core/folder_lifecycle.hpp"
#include "core/audit.hpp"
#include "core/child_env.hpp"
#include "core/sysx.hpp"
#include "core/folder_overlay.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_repo.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/overlay_snapshot.hpp"
#include "core/walk_dir.hpp"

#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <type_traits>

extern char **environ;

namespace ws {

std::string trim_space(std::string_view text);
std::string go_errno_text(int err);

ShadowCaptured shadow_exec_capture(const std::vector<std::string> &argv, const std::vector<std::string> &env,
                                   std::string_view in) {
    ShadowCaptured got;
    if (argv.empty()) {
        got.err = "folder shadow: empty argv";
        return got;
    }
    // perror("exec") on a failed exec, and a failed chdir does not stop the
    // exec: that is what this function did before the spawn moved into sysx.
    auto spawned = sysx::spawn_replaced_env_session(argv[0], std::vector<std::string>(argv.begin() + 1, argv.end()),
                                                    env, "/", true, false);
    if (!spawned) {
        got.err = std::strerror(spawned.error());
        return got;
    }
    std::size_t off = 0;
    while (off < in.size()) {
        const ssize_t n = ::write(spawned->stdin_write.as_raw_fd(), in.data() + off, in.size() - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += static_cast<std::size_t>(n);
    }
    spawned->stdin_write.reset();
    const auto read_fd = [](int fd) {
        std::string s;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (n == 0) {
                break;
            }
            s.append(buf, static_cast<std::size_t>(n));
        }
        return s;
    };
    got.out = read_fd(spawned->stdout_read.as_raw_fd());
    got.err = read_fd(spawned->stderr_read.as_raw_fd());
    spawned->stdout_read.reset();
    spawned->stderr_read.reset();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) {
        got.code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        got.code = -WTERMSIG(status);
    }
    return got;
}

namespace {

std::mutex g_trace_mu;
std::vector<ShadowGitCall> g_trace;

IoError err_text(std::string text) { return IoError(0, std::move(text)); }

std::string join_path(std::string_view a, std::string_view b) {
    if (a.empty() || a == ".") {
        return std::string(b);
    }
    if (b.empty()) {
        return std::string(a);
    }
    if (a.back() == '/') {
        return std::string(a) + std::string(b);
    }
    return std::string(a) + "/" + std::string(b);
}

// filepath.Dir, the same rule folder_fuse.cpp documents: the last separator
// is included in the prefix that is then cleaned of a trailing slash.
std::string go_dir(std::string path) {
    const auto sep = path.rfind('/');
    if (sep == std::string::npos) {
        return ".";
    }
    path.resize(sep);
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path.empty() ? std::string("/") : path;
}

std::string scratch_path(const FolderRecord &folder) { return join_path(folder.store, "scratch"); }

std::vector<std::string> current_env() {
    std::vector<std::string> out;
    for (char **p = environ; p != nullptr && *p != nullptr; ++p) {
        out.emplace_back(*p);
    }
    return out;
}

void env_set(std::vector<std::string> &env, std::string_view key, std::string_view value) {
    const std::string prefix = std::string(key) + "=";
    for (std::string &kv : env) {
        if (kv.rfind(prefix, 0) == 0) {
            kv = prefix + std::string(value);
            return;
        }
    }
    env.push_back(prefix + std::string(value));
}

struct Captured {
    int code = -1;
    std::string out;
    std::string err;
};

Captured exec_capture(const std::vector<std::string> &argv, const std::vector<std::string> &env,
                      std::string_view in, bool record) {
    if (record) {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        g_trace.push_back(ShadowGitCall{argv, std::string(in)});
    }
    // The spawn, the pipes and the wait live in shadow_exec_capture so a test
    // of the session looks at the same child the job starts (R13).
    const ShadowCaptured ran = shadow_exec_capture(argv, env, in);
    Captured got;
    got.code = ran.code;
    got.out = ran.out;
    got.err = ran.err;
    return got;
}

std::string join_args(const std::vector<std::string> &args) {
    std::string s;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i != 0) {
            s.push_back(' ');
        }
        s += args[i];
    }
    return s;
}

// serviceGit's argv, program name first. The -c flags are service_git_argv.
std::vector<std::string> service_argv(const FolderRecord &folder, const std::vector<std::string> &args) {
    std::vector<std::string> argv = {"git"};
    const std::vector<std::string> rest = service_git_argv(folder, args);
    argv.insert(argv.end(), rest.begin(), rest.end());
    return argv;
}

std::vector<std::string> nosym_argv(const std::string &mountpoint, const std::vector<std::string> &git_argv) {
    std::vector<std::string> argv = no_sym_follow(mountpoint);
    argv.insert(argv.end(), git_argv.begin(), git_argv.end());
    return argv;
}

struct GitFail {
    std::string text;
};

std::expected<std::string, IoError> run_recorded(const std::vector<std::string> &argv,
                                                const std::vector<std::string> &env, std::string_view in,
                                                std::string_view fail_prefix, int ok_exit = 0) {
    Captured got = exec_capture(argv, env, in, true);
    if (got.code != ok_exit) {
        const std::string status = got.code < 0 ? "signal " + std::to_string(-got.code)
                                                : "exit status " + std::to_string(got.code);
        return std::unexpected(err_text(std::string(fail_prefix) + ": " + status + ": " + trim_space(got.err)));
    }
    return trim_space(std::move(got.out));
}

std::expected<std::string, IoError> shadow_git(const std::string &repo, const std::vector<std::string> &args) {
    std::vector<std::string> argv = {"git"};
    const std::vector<std::string> prefix = shadow_git_argv(args);
    argv.insert(argv.end(), prefix.begin(), prefix.end());
    std::vector<std::string> env = scrub_env(current_env());
    env_set(env, "GIT_DIR", repo);
    env_set(env, "GIT_CONFIG_GLOBAL", "/dev/null");
    env_set(env, "GIT_CONFIG_SYSTEM", "/dev/null");
    env_set(env, "GIT_CONFIG_NOSYSTEM", "1");
    env_set(env, "GIT_NO_LAZY_FETCH", "1");
    env_set(env, "GIT_NO_REPLACE_OBJECTS", "1");
    const std::string prefix_err = "shadow repository " + repo + ": git " + join_args(args);
    return run_recorded(argv, env, {}, prefix_err);
}



bool is_oid(std::string_view v) {
    if (v.size() != 40) {
        return false;
    }
    for (char c : v) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> read_regular(const std::string &path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}



std::expected<struct stat, IoError> lstat_nofollow(const std::string &root, const std::string &rel) {
    std::string cur = root;
    std::string rest = rel;
    while (!rest.empty()) {
        const auto slash = rest.find('/');
        const std::string part = slash == std::string::npos ? rest : rest.substr(0, slash);
        rest = slash == std::string::npos ? std::string() : rest.substr(slash + 1);
        if (part.empty() || part == ".") {
            continue;
        }
        cur = join_path(cur, part);
        struct stat st {};
        if (::lstat(cur.c_str(), &st) != 0) {
            return std::unexpected(IoError(errno));
        }
        if (rest.empty()) {
            return st;
        }
        if (S_ISLNK(st.st_mode)) {
            return std::unexpected(err_text("symlink " + cur));
        }
        if (!S_ISDIR(st.st_mode)) {
            return std::unexpected(IoError(ENOTDIR));
        }
    }
    struct stat st {};
    if (::lstat(root.c_str(), &st) != 0) {
        return std::unexpected(IoError(errno));
    }
    return st;
}

std::expected<std::string, IoError> read_nofollow(const std::string &root, const std::string &rel) {
    auto st = lstat_nofollow(root, rel);
    if (!st) {
        return std::unexpected(st.error());
    }
    if (!S_ISREG(st->st_mode)) {
        return std::unexpected(err_text("not a regular file " + rel));
    }
    auto data = read_regular(join_path(root, rel));
    if (!data) {
        return std::unexpected(err_text("read " + rel));
    }
    return *data;
}

std::expected<std::string, IoError> readlink_nofollow(const std::string &root, const std::string &rel) {
    const std::string path = join_path(root, rel);
    char buf[4096];
    const ssize_t n = ::readlink(path.c_str(), buf, sizeof buf);
    if (n < 0) {
        return std::unexpected(IoError(errno));
    }
    return std::string(buf, static_cast<std::size_t>(n));
}

std::string view_ref(const std::string &git_dir, std::string name) {
    for (int i = 0; i < 5; ++i) {
        auto data = read_regular(join_path(git_dir, name));
        if (!data) {
            break;
        }
        const std::string v = trim_space(*data);
        if (v.rfind("ref: ", 0) == 0) {
            name = v.substr(5);
            continue;
        }
        if (is_oid(v)) {
            return v;
        }
        return {};
    }
    auto packed = read_regular(join_path(git_dir, "packed-refs"));
    if (!packed) {
        return {};
    }
    std::istringstream in(*packed);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto sp = line.find(' ');
        if (sp == std::string::npos) {
            continue;
        }
        const std::string oid = trim_space(line.substr(0, sp));
        const std::string ref = trim_space(line.substr(sp + 1));
        if (ref == name && is_oid(oid)) {
            return oid;
        }
    }
    return {};
}

std::map<std::string, std::string> view_refs(const std::string &git_dir, const std::vector<std::string> &prefixes) {
    std::map<std::string, std::string> refs;
    if (auto packed = read_regular(join_path(git_dir, "packed-refs"))) {
        std::istringstream in(*packed);
        std::string line;
        while (std::getline(in, line)) {
            const std::string t = trim_space(line);
            const auto cut = t.find(' ');
            if (cut == std::string::npos) {
                continue;
            }
            const std::string oid = t.substr(0, cut);
            const std::string ref = t.substr(cut + 1);
            if (!is_oid(oid)) {
                continue;
            }
            for (const std::string &p : prefixes) {
                if (ref.rfind(p + "/", 0) == 0) {
                    refs[ref] = oid;
                }
            }
        }
    }
    std::error_code ec;
    for (const std::string &p : prefixes) {
        const std::string root = join_path(git_dir, p);
        if (!std::filesystem::exists(root, ec)) {
            continue;
        }
        for (const auto &ent : std::filesystem::recursive_directory_iterator(root, ec)) {
            if (!ent.is_regular_file()) {
                continue;
            }
            std::string rel = ent.path().string().substr(git_dir.size());
            if (!rel.empty() && rel.front() == '/') {
                rel.erase(rel.begin());
            }
            const std::string oid = view_ref(git_dir, rel);
            if (!oid.empty()) {
                refs[rel] = oid;
            }
        }
    }
    return refs;
}

std::string now_rfc3339() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm {};
    ::gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

json::Value sorted_object(std::map<std::string, json::Value> fields) {
    std::vector<std::pair<std::string, json::Value>> pairs;
    for (auto &f : fields) {
        pairs.emplace_back(f.first, std::move(f.second));
    }
    return json::Value::object(std::move(pairs));
}

std::string waiting_reason(const std::vector<std::string> &missing) {
    std::string what = "objects of HEAD, the branches, tags or index (";
    const std::size_t n = std::min<std::size_t>(3, missing.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (i != 0) {
            what += ", ";
        }
        what += missing[i];
    }
    what += ")";
    return what +
           ": not in the service's repositories (the shadow repository, the canonical objects); the engine does not "
           "read the client's object store, so the folder waits for its next request, whose pack delivers them "
           "(ruling F8)";
}

struct Take {
    const FolderRecord *folder = nullptr;
    std::string fuse;
    std::string store;
    std::string base;
    std::string published;
    std::string scratch;
    std::string view;
    std::string objects;
    std::string git_view;
    std::string shadow;
    std::vector<std::string> extra;
    std::vector<std::string> env(const std::string &index) const {
        std::vector<std::string> alts = {join_path(git_view, "objects"), join_path(shadow, "objects"), store};
        alts.insert(alts.end(), extra.begin(), extra.end());
        std::vector<std::string> e = scrub_env(current_env());
        env_set(e, "GIT_DIR", git_view);
        env_set(e, "GIT_CONFIG_GLOBAL", "/dev/null");
        env_set(e, "GIT_CONFIG_SYSTEM", "/dev/null");
        env_set(e, "GIT_CONFIG_NOSYSTEM", "1");
        env_set(e, "GIT_OPTIONAL_LOCKS", "0");
        env_set(e, "GIT_AUTHOR_NAME", "overlayfs-pipeline");
        env_set(e, "GIT_AUTHOR_EMAIL", "overlayfs-pipeline@localhost");
        env_set(e, "GIT_COMMITTER_NAME", "overlayfs-pipeline");
        env_set(e, "GIT_COMMITTER_EMAIL", "overlayfs-pipeline@localhost");
        std::string joined;
        for (std::size_t i = 0; i < alts.size(); ++i) {
            if (i != 0) {
                joined.push_back(':');
            }
            joined += alts[i];
        }
        env_set(e, "GIT_ALTERNATE_OBJECT_DIRECTORIES", joined);
        env_set(e, "GIT_NO_LAZY_FETCH", "1");
        env_set(e, "GIT_NO_REPLACE_OBJECTS", "1");
        env_set(e, "GIT_WORK_TREE", view);
        env_set(e, "GIT_OBJECT_DIRECTORY", objects);
        if (!index.empty()) {
            env_set(e, "GIT_INDEX_FILE", index);
        }
        return e;
    }
    std::expected<std::string, IoError> git(std::string_view in, const std::string &work, const std::string &index,
                                           const std::vector<std::string> &args, int ok_exit = 0) const {
        std::vector<std::string> argv;
        if (work.empty()) {
            argv = service_argv(*folder, args);
        } else {
            argv = nosym_argv(work, service_argv(*folder, args));
        }
        const std::string prefix = "folder " + folder->id + ": git " + join_args(args);
        return run_recorded(argv, env(index), in, prefix, ok_exit);
    }
};

std::expected<std::vector<std::string>, IoError> recover_index(Take &s) {
    auto listed = s.git({}, s.view, "", {"ls-files", "-s", "-z"});
    if (!listed) {
        return std::unexpected(listed.error());
    }
    struct Entry {
        std::string mode;
        std::string path;
    };
    std::map<std::string, Entry> need;
    std::vector<std::string> oids;
    std::string cur;
    for (std::size_t i = 0; i <= listed->size(); ++i) {
        if (i == listed->size() || (*listed)[i] == '\0') {
            const auto tab = cur.find('\t');
            if (tab != std::string::npos) {
                const std::string meta = cur.substr(0, tab);
                const std::string path = cur.substr(tab + 1);
                std::istringstream ms(meta);
                std::string mode, oid;
                ms >> mode >> oid;
                if (!oid.empty() && mode != "160000" && !need.count(oid)) {
                    need[oid] = Entry{mode, path};
                    oids.push_back(oid);
                }
            }
            cur.clear();
        } else {
            cur.push_back((*listed)[i]);
        }
    }
    if (oids.empty()) {
        return std::vector<std::string>{};
    }
    std::string body;
    for (const std::string &oid : oids) {
        body += oid;
        body.push_back('\n');
    }
    auto check = s.git(body, "", "", {"cat-file", "--batch-check"});
    if (!check) {
        return std::unexpected(check.error());
    }
    std::vector<std::string> still;
    std::istringstream lines(*check);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.size() < 8 || line.rfind(" missing") != line.size() - 8) {
            continue;
        }
        const std::string oid = line.substr(0, line.find(' '));
        auto it = need.find(oid);
        if (it == need.end()) {
            continue;
        }
        const Entry &ent = it->second;
        bool recovered = false;
        if (ent.mode == "120000") {
            auto st = lstat_nofollow(s.view, ent.path);
            if (st && S_ISLNK(st->st_mode)) {
                auto target = readlink_nofollow(s.view, ent.path);
                if (!target) {
                    return std::unexpected(target.error());
                }
                auto got = s.git(*target, "", "", {"hash-object", "-w", "--no-filters", "--stdin"});
                if (!got) {
                    return std::unexpected(got.error());
                }
                recovered = *got == oid;
            }
        } else {
            auto st = lstat_nofollow(s.view, ent.path);
            if (!st) {
                if (st.error().errno_value == ENOENT) {
                    still.push_back(ent.path);
                    continue;
                }
                return std::unexpected(st.error());
            }
            if (!S_ISREG(st->st_mode)) {
                still.push_back(ent.path);
                continue;
            }
            auto data = read_nofollow(s.view, ent.path);
            if (!data) {
                return std::unexpected(data.error());
            }
            auto got = s.git(*data, "", "", {"hash-object", "-w", "--no-filters", "--stdin"});
            if (!got) {
                return std::unexpected(got.error());
            }
            recovered = *got == oid;
        }
        if (!recovered) {
            still.push_back(ent.path);
        }
    }
    return still;
}

std::expected<std::vector<std::string>, IoError> git_state_missing(Take &s, std::vector<std::string> tips) {
    std::vector<std::string> uniq;
    std::set<std::string> seen;
    for (const std::string &t : tips) {
        if (!t.empty() && seen.insert(t).second) {
            uniq.push_back(t);
        }
    }
    if (uniq.empty()) {
        return std::vector<std::string>{};
    }
    std::string body;
    for (const std::string &t : uniq) {
        body += t;
        body.push_back('\n');
    }
    auto check = s.git(body, "", "", {"cat-file", "--batch-check"});
    if (!check) {
        return uniq;
    }
    std::vector<std::string> missing;
    std::istringstream lines(*check);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.size() >= 8 && line.rfind(" missing") == line.size() - 8) {
            missing.push_back(line.substr(0, line.find(' ')));
        }
    }
    if (!missing.empty()) {
        return missing;
    }
    std::string revs = body;
    if (!s.published.empty()) {
        revs += "^" + s.published + "\n";
    }
    auto walk = s.git(revs, "", "", {"rev-list", "--objects", "--missing=print", "--stdin"});
    if (!walk) {
        return std::vector<std::string>{"(rev-list: " + walk.error().to_string() + ")"};
    }
    std::istringstream wlines(*walk);
    while (std::getline(wlines, line)) {
        if (!line.empty() && line[0] == '?') {
            missing.push_back(line.substr(1));
        }
    }
    return missing;
}

struct HeldMount {
    std::string path;
    HeldMount() = default;
    explicit HeldMount(std::string p) : path(std::move(p)) {}
    HeldMount(const HeldMount &) = delete;
    HeldMount &operator=(const HeldMount &) = delete;
    HeldMount(HeldMount &&other) noexcept : path(std::move(other.path)) { other.path.clear(); }
    HeldMount &operator=(HeldMount &&other) noexcept {
        if (this != &other) {
            release();
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }
    ~HeldMount() {
        if (!path.empty()) {
            (void)unmount_quiet(path);
        }
    }
    void release() {
        if (!path.empty()) {
            (void)unmount_quiet(path);
            path.clear();
        }
    }
};
static_assert(!std::is_copy_constructible_v<HeldMount>);
static_assert(!std::is_copy_assignable_v<HeldMount>);

std::expected<ShadowReport, IoError> take_shadow(Take &s) {
    ShadowReport rep;
    auto mask = overlay_gitfile_mask(folder_upper(*s.folder), s.git_view, s.scratch, s.folder->build_dirs);
    if (!mask) {
        return std::unexpected(mask.error());
    }
    std::vector<std::string> layers;
    if (!mask->empty()) {
        layers.push_back(*mask);
    }
    layers.push_back(folder_upper(*s.folder));
    layers.insert(layers.end(), s.folder->lowers.begin(), s.folder->lowers.end());
    std::string joined;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (i != 0) {
            joined.push_back(':');
        }
        joined += layers[i];
    }
    (void)unmount_quiet(s.view);
    auto up = mount_view(s.fuse, s.folder->id, s.view, "lowerdir=" + joined);
    if (!up) {
        return std::unexpected(up.error());
    }
    HeldMount mounted{s.view};
    auto refs = view_refs(s.git_view, {"refs/heads", "refs/tags"});
    std::vector<std::string> tips = {view_ref(s.git_view, "HEAD")};
    for (const auto &r : refs) {
        tips.push_back(r.second);
    }
    auto missing = git_state_missing(s, tips);
    if (!missing) {
        return std::unexpected(missing.error());
    }
    if (missing->empty()) {
        auto still = recover_index(s);
        if (!still) {
            return std::unexpected(still.error());
        }
        std::vector<std::string> gone;
        for (const std::string &p : *still) {
            gone.push_back("index entries " + p.substr(0, std::min<std::size_t>(3, p.size())));
        }
        *missing = std::move(gone);
    }
    if (!missing->empty()) {
        rep.waiting = waiting_reason(*missing);
        return rep;
    }
    auto head = s.git({}, s.view, "", {"rev-parse", "--verify", "HEAD^{commit}"});
    if (!head) {
        return std::unexpected(head.error());
    }
    auto head_tree = s.git({}, s.view, "", {"rev-parse", "HEAD^{tree}"});
    if (!head_tree) {
        return std::unexpected(head_tree.error());
    }
    const std::string idx = join_path(s.scratch, "index");
    if (auto index_bytes = read_regular(join_path(s.git_view, "index"))) {
        std::ofstream out(idx, std::ios::binary);
        out << *index_bytes;
        ::chmod(idx.c_str(), 0600);
    } else {
        auto read_tree = s.git({}, s.view, idx, {"read-tree", "HEAD"});
        if (!read_tree) {
            return std::unexpected(read_tree.error());
        }
    }
    auto i_tree = s.git({}, s.view, idx, {"write-tree"});
    if (!i_tree) {
        return std::unexpected(i_tree.error());
    }
    auto added = s.git({}, s.view, idx, {"add", "-A"});
    if (!added) {
        return std::unexpected(added.error());
    }
    auto w_tree = s.git({}, s.view, idx, {"write-tree"});
    if (!w_tree) {
        return std::unexpected(w_tree.error());
    }
    auto listed = s.git({}, s.view, "", {"ls-tree", "-r", "-z", *w_tree});
    if (!listed) {
        return std::unexpected(listed.error());
    }
    std::vector<std::string> gitlinks;
    {
        std::string cur;
        for (std::size_t i = 0; i <= listed->size(); ++i) {
            if (i == listed->size() || (*listed)[i] == '\0') {
                if (cur.rfind("160000 ", 0) == 0) {
                    const auto tab = cur.find('\t');
                    if (tab != std::string::npos) {
                        gitlinks.push_back(cur.substr(tab + 1));
                    }
                }
                cur.clear();
            } else {
                cur.push_back((*listed)[i]);
            }
        }
    }
    auto listed_upper = upper_files(folder_upper(*s.folder));
    if (!listed_upper) {
        return std::unexpected(listed_upper.error());
    }
    const std::vector<std::string> &files = *listed_upper;
    std::map<std::string, std::vector<std::string>> groups;
    for (const std::string &q : files) {
        std::string owner;
        for (const std::string &gl : gitlinks) {
            if (q.rfind(gl + "/", 0) == 0 && gl.size() > owner.size()) {
                owner = gl;
            }
        }
        groups[owner].push_back(q);
    }
    std::vector<std::string> ignored;
    for (const auto &g : groups) {
        const std::string &owner = g.first;
        std::vector<std::string> in_paths = g.second;
        std::string dir = s.git_view;
        if (!owner.empty()) {
            dir = join_path(join_path(s.git_view, "modules"), owner);
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) {
                continue;
            }
            in_paths.clear();
            for (const std::string &q : g.second) {
                in_paths.push_back(q.substr(owner.size() + 1));
            }
        }
        std::string in;
        for (const std::string &q : in_paths) {
            in += q;
            in.push_back('\0');
        }
        std::vector<std::string> argv = nosym_argv(s.view, service_argv(*s.folder, {"check-ignore", "--stdin", "-z"}));
        std::vector<std::string> env;
        if (owner.empty()) {
            env = s.env("");
        } else {
            env = folder_git_env(dir, {});
            env_set(env, "GIT_WORK_TREE", join_path(s.view, owner));
        }
        Captured got = exec_capture(argv, env, in, true);
        if (got.code != 0 && got.code != 1) {
            return std::unexpected(err_text("folder " + s.folder->id + ": check-ignore in \"" + owner +
                                            "\": exit status " + std::to_string(got.code) + ": " + trim_space(got.err)));
        }
        std::string cur;
        for (std::size_t i = 0; i <= got.out.size(); ++i) {
            if (i == got.out.size() || got.out[i] == '\0') {
                if (!cur.empty()) {
                    if (!owner.empty()) {
                        cur = owner + "/" + cur;
                    }
                    ignored.push_back(cur);
                }
                cur.clear();
            } else {
                cur.push_back(got.out[i]);
            }
        }
    }
    std::sort(ignored.begin(), ignored.end());
    ignored.erase(std::unique(ignored.begin(), ignored.end()), ignored.end());
    std::vector<std::string> work, unstored, stored;
    for (const std::string &q : ignored) {
        bool worth = !under_build_dir(q, s.folder->build_dirs);
        for (const std::string &g : s.folder->ignored_work) {
            worth = worth || glob_case(g, q);
        }
        if (!worth) {
            continue;
        }
        work.push_back(q);
        bool sub = false;
        for (const std::string &gl : gitlinks) {
            sub = sub || q.rfind(gl + "/", 0) == 0;
        }
        if (sub) {
            unstored.push_back(q);
        } else {
            stored.push_back(q);
        }
    }
    std::string s_tree = *w_tree;
    if (!stored.empty()) {
        std::string spec;
        for (const std::string &q : stored) {
            spec += q;
            spec.push_back('\0');
        }
        auto forced = s.git(spec, s.view, idx, {"add", "-f", "--pathspec-from-file=-", "--pathspec-file-nul"});
        if (!forced) {
            return std::unexpected(forced.error());
        }
        auto written = s.git({}, s.view, idx, {"write-tree"});
        if (!written) {
            return std::unexpected(written.error());
        }
        s_tree = *written;
    }
    std::map<std::string, std::string> modes;
    auto mode_list = s.git({}, s.view, "", {"ls-tree", "-r", "-z", s_tree});
    if (!mode_list) {
        return std::unexpected(mode_list.error());
    }
    {
        std::string cur;
        for (std::size_t i = 0; i <= mode_list->size(); ++i) {
            if (i == mode_list->size() || (*mode_list)[i] == '\0') {
                const auto tab = cur.find('\t');
                if (tab != std::string::npos) {
                    std::istringstream ms(cur.substr(0, tab));
                    std::string mode, kind, oid;
                    ms >> mode >> kind >> oid;
                    const std::string path = cur.substr(tab + 1);
                    if (mode == "100644" || mode == "100755") {
                        auto st = lstat_nofollow(s.view, path);
                        if (st) {
                            const unsigned want = mode == "100755" ? 0755u : 0644u;
                            const unsigned perm = st->st_mode & 07777u;
                            if (perm != want) {
                                char buf[8];
                                std::snprintf(buf, sizeof buf, "%04o", perm);
                                modes[path] = buf;
                            }
                        }
                    }
                }
                cur.clear();
            } else {
                cur.push_back((*mode_list)[i]);
            }
        }
    }
    mounted.release();
    auto ref_out = s.git({}, "", "", {"for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags"});
    if (!ref_out) {
        return std::unexpected(ref_out.error());
    }
    std::map<std::string, std::string> refmap;
    {
        std::istringstream in(*ref_out);
        std::string line;
        while (std::getline(in, line)) {
            line = trim_space(line);
            const auto sp = line.find(' ');
            if (sp != std::string::npos) {
                refmap[line.substr(0, sp)] = line.substr(sp + 1);
            }
        }
    }
    rep.head = *head;
    rep.head_tree = *head_tree;
    rep.index_tree = *i_tree;
    rep.w_tree = s_tree;
    rep.clean = *i_tree == *head_tree && *w_tree == *head_tree;
    rep.ignored_work = work;
    rep.ignored_work_not_stored = unstored;
    rep.ignored_build = static_cast<int>(ignored.size() - work.size());
    for (const auto &m : modes) {
        rep.modes.emplace_back(m.first, m.second);
    }
    // Previous shadow, read without following the job's own trace of the view.
    std::string prev, prev_w, prev_record;
    {
        const std::string repo = s.shadow;
        std::error_code ec;
        if (std::filesystem::exists(repo, ec)) {
            auto commit = shadow_git(repo, {"rev-parse", "--verify", "-q", std::string(kShadowRefPrefix) + s.folder->id + "^{commit}"});
            if (commit && !commit->empty()) {
                auto body = shadow_git(repo, {"cat-file", "commit", *commit});
                if (body) {
                    const auto nl = body->find('\n');
                    if (nl != std::string::npos) {
                        std::istringstream first(body->substr(0, nl));
                        std::string tag, tree;
                        first >> tag >> tree;
                        if (tag == "tree") {
                            prev_w = tree;
                        }
                    }
                    const auto first_blank = body->find("\n\n");
                    const auto blank = first_blank == std::string::npos ? std::string::npos : body->find("\n\n", first_blank + 2);
                    if (blank != std::string::npos && blank + 2 < body->size()) {
                        prev_record = body->substr(blank + 2);
                        prev = *commit;
                    }
                }
                auto miss = shadow_git(repo, {"rev-list", "--objects", "--missing=print", *commit, "--"});
                if (!miss) {
                    prev.clear();
                } else {
                    std::istringstream in(*miss);
                    std::string line;
                    while (std::getline(in, line)) {
                        if (!line.empty() && line[0] == '?') {
                            prev.clear();
                        }
                    }
                }
            }
        }
    }
    auto record_field = [&](std::string_view key) -> std::string {
        auto parsed = json::parse(prev_record);
        if (!parsed || !parsed->is_object()) {
            return {};
        }
        const json::Value *f = parsed->field(key);
        if (f == nullptr) {
            return {};
        }
        if (f->kind() == json::Value::Kind::String) {
            return f->str();
        }
        return f->dump();
    };
    auto same_dump = [&](std::string_view key, const json::Value &fresh) {
        auto parsed = json::parse(prev_record);
        if (!parsed) {
            return false;
        }
        const json::Value *f = parsed->field(key);
        if (f == nullptr) {
            return false;
        }
        return f->dump() == fresh.dump();
    };
    json::Value refs_json = [&] {
        std::map<std::string, json::Value> m;
        for (const auto &r : refmap) {
            m.emplace(r.first, json::Value::string(r.second));
        }
        return sorted_object(std::move(m));
    }();
    json::Value modes_json = [&] {
        std::map<std::string, json::Value> m;
        for (const auto &r : modes) {
            m.emplace(r.first, json::Value::string(r.second));
        }
        return sorted_object(std::move(m));
    }();
    if (!prev.empty() && prev_w == s_tree && record_field("head") == *head && same_dump("index_tree", json::Value::string(*i_tree)) &&
        same_dump("refs", refs_json) && same_dump("modes", modes_json)) {
        rep.commit = prev;
        rep.unchanged = true;
        rep.taken = record_field("taken");
        return rep;
    }
    const std::string taken = now_rfc3339();
    std::map<std::string, json::Value> rec_fields;
    rec_fields.emplace("base", json::Value::string(s.base));
    rec_fields.emplace("folder", json::Value::string(s.folder->id));
    rec_fields.emplace("head", json::Value::string(*head));
    rec_fields.emplace("index_tree", json::Value::string(*i_tree));
    rec_fields.emplace("modes", std::move(modes_json));
    rec_fields.emplace("refs", std::move(refs_json));
    rec_fields.emplace("taken", json::Value::string(taken));
    const std::string rec_json = sorted_object(std::move(rec_fields)).dump();
    auto index_commit = s.git({}, "", "", {"commit-tree", *i_tree, "-p", *head, "-m", "folder shadow: index"});
    if (!index_commit) {
        return std::unexpected(index_commit.error());
    }
    std::vector<std::string> parents = {*head, *index_commit};
    std::set<std::string> seen_p{*head, *index_commit};
    std::vector<std::string> more;
    for (const auto &r : refmap) {
        if (seen_p.insert(r.second).second) {
            more.push_back(r.second);
        }
    }
    std::sort(more.begin(), more.end());
    parents.insert(parents.end(), more.begin(), more.end());
    std::vector<std::string> argv = {"commit-tree", s_tree};
    for (const std::string &p : parents) {
        argv.push_back("-p");
        argv.push_back(p);
    }
    const std::string msg = "overlayfs-pipeline folder shadow " + s.folder->id + "\n\n" + rec_json + "\n";
    auto commit = s.git(msg, "", "", argv);
    if (!commit) {
        return std::unexpected(commit.error());
    }
    const std::string shadow_objs = join_path(s.shadow, "objects");
    std::error_code ec;
    std::filesystem::create_directories(join_path(shadow_objs, "pack"), ec);
    if (ec) {
        return std::unexpected(IoError(ec.value()));
    }
    std::string revs = *commit + "\n";
    for (const std::string &q : {s.published, prev}) {
        if (!q.empty()) {
            revs += "^" + q + "\n";
        }
    }
    const std::string pack_path = join_path(join_path(shadow_objs, "pack"), "pack");
    std::vector<std::string> pack_argv =
        service_argv(*s.folder, {"-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs",
                                 "--honor-pack-keep", "-q", pack_path});
    std::vector<std::string> pack_alts = {s.objects, join_path(s.git_view, "objects"), s.store};
    pack_alts.insert(pack_alts.end(), s.extra.begin(), s.extra.end());
    std::vector<std::string> pack_env = folder_git_env(s.shadow, pack_alts);
    env_set(pack_env, "GIT_OBJECT_DIRECTORY", shadow_objs);
    Captured packed = exec_capture(pack_argv, pack_env, revs, true);
    if (packed.code != 0) {
        return std::unexpected(err_text("folder " + s.folder->id + ": pack the shadow state: exit status " +
                                        std::to_string(packed.code) + ": " + trim_space(packed.err)));
    }
    std::vector<std::string> upd = {"-c", "core.fsync=all", "update-ref", "-m", "shadow " + taken,
                                    std::string(kShadowRefPrefix) + s.folder->id, *commit};
    if (!prev.empty()) {
        upd.push_back(prev);
    }
    auto updated = shadow_git(s.shadow, upd);
    if (!updated) {
        return std::unexpected(updated.error());
    }
    rep.commit = *commit;
    rep.taken = taken;
    return rep;
}

// lockShadowObjects is folder_repo.cpp's lock_objects: Go has one
// lockShadowObjects (folder_agent.go:865), and keep_plan_objects takes the
// same lock.

std::expected<void, IoError> drop_keeps(const std::string &repo) {
    auto lock = lock_objects(repo);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    const std::string pack = join_path(join_path(repo, "objects"), "pack");
    std::error_code ec;
    if (!std::filesystem::is_directory(pack, ec)) {
        return {};
    }
    for (const auto &ent : std::filesystem::directory_iterator(pack, ec)) {
        const std::string name = ent.path().filename().string();
        if (name.rfind("pack-", 0) != 0 || name.size() < 5 || name.substr(name.size() - 5) != ".keep") {
            continue;
        }
        auto data = read_regular(ent.path().string());
        if (data && *data == "overlayfs-pipeline: the client's newest delivery\n") {
            if (::unlink(ent.path().c_str()) != 0) {
                return std::unexpected(IoError(errno));
            }
        }
    }
    return {};
}

std::expected<void, IoError> gc_shadow(const std::string &repo) {
    auto lock = lock_objects(repo);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    auto repacked = shadow_git(repo, {"-c", "pack.threads=1", "repack", "-a", "-d", "-l", "-q"});
    if (!repacked) {
        return std::unexpected(repacked.error());
    }
    auto pruned = shadow_git(repo, {"prune", "--expire=now"});
    if (!pruned) {
        return std::unexpected(pruned.error());
    }
    return {};
}

int pack_count(const std::string &repo) {
    const std::string pack = join_path(join_path(repo, "objects"), "pack");
    std::error_code ec;
    int n = 0;
    if (!std::filesystem::is_directory(pack, ec)) {
        return 0;
    }
    for (const auto &ent : std::filesystem::directory_iterator(pack, ec)) {
        const std::string name = ent.path().filename().string();
        if (name.size() > 5 && name.substr(name.size() - 5) == ".pack") {
            ++n;
        }
    }
    return n;
}

std::vector<std::string> shadow_refs_of(const FolderRecord &folder) {
    return {std::string(kShadowRefPrefix) + folder.id, std::string(kShadowHeadRef) + folder.id,
            std::string(kGitStateRef) + folder.id};
}

std::expected<void, IoError> reset_refs(const FolderRecord &folder, const std::string &repo,
                                       const std::map<std::string, std::string> &before) {
    for (const std::string &ref : shadow_refs_of(folder)) {
        std::expected<std::string, IoError> ran;
        auto it = before.find(ref);
        if (it == before.end() || it->second.empty()) {
            ran = shadow_git(repo, {"update-ref", "-d", ref});
        } else {
            ran = shadow_git(repo, {"update-ref", ref, it->second});
        }
        if (!ran) {
            return std::unexpected(ran.error());
        }
    }
    return {};
}

std::uint64_t shadow_cap_of(const FolderRecord &folder) {
    return static_cast<std::uint64_t>(std::max<std::int64_t>(folder.max_upper_bytes, 1));
}

} // namespace

std::uint64_t dir_bytes(const std::string &root) {
    std::uint64_t total = 0;
    std::set<std::uint64_t> seen;
    (void)walk_dir(root, [&](const WalkEntry &e) -> std::expected<Walk, IoError> {
        struct stat st {};
        if (e.error == nullptr && ::lstat(e.path.c_str(), &st) == 0 && seen.insert(st.st_ino).second) {
            total += static_cast<std::uint64_t>(st.st_blocks) * 512;
        }
        return Walk::Continue;
    });
    return total;
}

const std::vector<ShadowGitCall> &last_shadow_git_calls() { return g_trace; }

std::string folder_shadow_job_json(const ShadowJobReport &report) {
    if (!report.waiting.empty()) {
        return json::Value::object({{"waiting", json::Value::string(report.waiting)}}).dump() + "\n";
    }
    const ShadowReport &shadow = report.shadow;
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("mode", json::Value::string(shadow.mode));
    fields.emplace_back("head", json::Value::string(shadow.head));
    fields.emplace_back("head_tree", json::Value::string(shadow.head_tree));
    fields.emplace_back("index_tree", json::Value::string(shadow.index_tree));
    fields.emplace_back("w_tree", json::Value::string(shadow.w_tree));
    fields.emplace_back("clean", json::Value::boolean(shadow.clean));
    fields.emplace_back("ignored_work", json::Value::strings(shadow.ignored_work));
    fields.emplace_back("ignored_work_not_stored", json::Value::strings(shadow.ignored_work_not_stored));
    fields.emplace_back("ignored_build", json::Value::integer(shadow.ignored_build));
    std::vector<std::pair<std::string, json::Value>> modes;
    for (const auto &[path, mode] : shadow.modes) {
        modes.emplace_back(path, json::Value::string(mode));
    }
    std::sort(modes.begin(), modes.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    fields.emplace_back("modes", json::Value::object(std::move(modes)));
    if (!shadow.commit.empty()) {
        fields.emplace_back("commit", json::Value::string(shadow.commit));
    }
    fields.emplace_back("unchanged", json::Value::boolean(shadow.unchanged));
    if (!shadow.taken.empty()) {
        fields.emplace_back("taken", json::Value::string(shadow.taken));
    }
    if (!report.waiting.empty()) {
        fields.emplace_back("waiting", json::Value::string(report.waiting));
    }
    fields.emplace_back("seconds", json::Value::number(json_float_text(shadow.seconds)));
    fields.emplace_back("git_work", json::Value::strings(report.git_work));
    if (!report.gitstate.empty()) {
        fields.emplace_back("gitstate", json::Value::string(report.gitstate));
    }
    if (report.refused) {
        fields.emplace_back("refused", json::Value::object({
            {"after", json::Value::number(std::to_string(report.refusal.after))},
            {"bytes", json::Value::number(std::to_string(report.refusal.bytes))},
            {"cap", json::Value::number(std::to_string(report.refusal.cap))},
        }));
    }
    fields.emplace_back("shadow_bytes", json::Value::number(std::to_string(report.shadow_bytes)));
    fields.emplace_back("shadow_cap", json::Value::number(std::to_string(report.shadow_cap)));
    std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return json::Value::object(std::move(fields)).dump() + "\n";
}

std::expected<ShadowReport, IoError> run_shadow(const ShadowRun &run) {
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        g_trace.clear();
    }
    if (!run.folder.git || run.folder.git->repo.empty()) {
        return std::unexpected(err_text("folder " + run.folder.id +
                                        " has no repository of its own (created before S3, or a kind without one); no shadow"));
    }
    const auto t0 = std::chrono::steady_clock::now();
    Take s;
    s.folder = &run.folder;
    s.fuse = run.fuse_bin;
    s.store = run.store.empty() ? join_path(run.folder.git->canonical, "objects") : run.store;
    s.base = run.base;
    s.published = run.published;
    s.scratch = scratch_path(run.folder) + "-shadow";
    s.view = join_path(s.scratch, "view");
    s.objects = join_path(s.scratch, "objects");
    if (!run.folder.git->sent_objects.empty() && join_path(run.folder.git->sent_objects, "objects") != s.store) {
        s.extra = {join_path(run.folder.git->sent_objects, "objects")};
    }
    exec_capture({"fusermount3", "-u", "-z", s.view}, scrub_env(current_env()), {}, false);
    std::error_code ec;
    std::filesystem::remove_all(s.scratch, ec);
    std::filesystem::create_directories(join_path(s.objects, "info"), ec);
    std::filesystem::create_directories(s.view, ec);
    if (ec) {
        return std::unexpected(IoError(ec.value()));
    }
    struct ScratchGuard {
        std::string path;
        ~ScratchGuard() {
            std::error_code e;
            std::filesystem::remove_all(path, e);
        }
    } guard{s.scratch};
    auto view = build_folder_git_view(run.folder);
    if (!view) {
        return std::unexpected(view.error());
    }
    s.git_view = *view;
    s.shadow = shadow_repo(run.folder);
    auto rep = take_shadow(s);
    if (!rep) {
        return std::unexpected(rep.error());
    }
    const auto ms = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    rep->seconds = ms;
    return rep;
}

std::expected<ShadowJobReport, IoError> folder_shadow_job(const ShadowRun &run, const GitStateFn &git_state) {
    if (!run.folder.git || run.folder.git->repo.empty()) {
        return std::unexpected(err_text("folder " + run.folder.id + " has no repository of its own; no shadow"));
    }
    const std::string repo = shadow_repo(run.folder);
    std::map<std::string, std::string> before;
    std::error_code ec;
    if (std::filesystem::exists(repo, ec)) {
        for (const std::string &ref : shadow_refs_of(run.folder)) {
            auto oid = shadow_git(repo, {"rev-parse", "-q", "--verify", ref});
            before[ref] = oid ? *oid : std::string();
        }
    }
    // The trace of run_shadow replaces the ref-read calls above. The job's
    // own calls after the take are appended by the functions below; the
    // before-read is not part of the golden argv. Clear happens inside
    // run_shadow, so snapshot the before-read out of the way.
    std::vector<ShadowGitCall> prelude;
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        prelude.swap(g_trace);
    }
    auto rep = run_shadow(run);
    if (!rep) {
        return std::unexpected(rep.error());
    }
    {
        std::lock_guard<std::mutex> lock(g_trace_mu);
        prelude.insert(prelude.end(), g_trace.begin(), g_trace.end());
        g_trace.swap(prelude);
    }
    ShadowJobReport job;
    job.shadow = *rep;
    job.shadow_cap = shadow_cap_of(run.folder);
    if (!rep->waiting.empty()) {
        job.waiting = rep->waiting;
        return job;
    }
    auto gs = git_state ? git_state(run.folder, run.fuse_bin) : folder_git_state(run.folder, run.fuse_bin);
    if (!gs) {
        return std::unexpected(err_text("folder " + run.folder.id + ": git state: " + gs.error().to_string()));
    }
    if (!gs->waiting.empty()) {
        auto reset = reset_refs(run.folder, repo, before);
        if (!reset) {
            return std::unexpected(reset.error());
        }
        job.waiting = gs->waiting;
        return job;
    }
    job.git_work = gs->work;
    job.gitstate = gs->commit;
    if (!rep->head.empty()) {
        auto head_ref = shadow_git(repo, {"update-ref", std::string(kShadowHeadRef) + run.folder.id, rep->head});
        if (!head_ref) {
            return std::unexpected(head_ref.error());
        }
    }
    std::vector<std::string> args = {"rev-list", "--objects", "--disk-usage"};
    for (const std::string &ref : shadow_refs_of(run.folder)) {
        auto oid = shadow_git(repo, {"rev-parse", "-q", "--verify", ref});
        if (oid && !oid->empty()) {
            args.push_back(*oid);
        }
    }
    if (run.folder.pending && !run.folder.pending->base.empty()) {
        args.push_back("^" + run.folder.pending->base);
    }
    auto usage = shadow_git(repo, args);
    if (!usage) {
        return std::unexpected(usage.error());
    }
    std::uint64_t need = 0;
    try {
        need = std::stoull(*usage);
    } catch (...) {
        return std::unexpected(err_text("shadow repository " + repo + ": disk-usage " + *usage));
    }
    if (need > job.shadow_cap) {
        auto reset = reset_refs(run.folder, repo, before);
        if (!reset) {
            return std::unexpected(reset.error());
        }
        auto collected = gc_shadow(repo);
        if (!collected) {
            return std::unexpected(collected.error());
        }
        job.refused = true;
        job.refusal = ShadowRefused{need, job.shadow_cap, dir_bytes(repo)};
    } else {
        auto dropped = drop_keeps(repo);
        if (!dropped) {
            return std::unexpected(dropped.error());
        }
        if (dir_bytes(repo) > job.shadow_cap / 2 || pack_count(repo) > 8) {
            auto collected = gc_shadow(repo);
            if (!collected) {
                return std::unexpected(collected.error());
            }
        }
    }
    job.shadow_bytes = dir_bytes(repo);
    return job;
}

std::expected<void, IoError> remove_shadow_repo_of(const std::string &repo) {
    std::error_code ec;
    if (!std::filesystem::exists(go_dir(repo), ec)) {
        return {};
    }
    auto lock = lock_objects(repo);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    std::filesystem::remove_all(repo, ec);
    if (ec) {
        return std::unexpected(IoError(ec.value(), "remove " + repo));
    }
    if (::unlink((repo + ".objects-lock").c_str()) != 0 && errno != ENOENT) {
        return std::unexpected(IoError(errno));
    }
    return {};
}

std::string record_path(const Layout &layout, std::string_view id) {
    const std::string remove = folder_remove_path(layout, id);
    const std::string suffix = ".remove";
    return remove.substr(0, remove.size() - suffix.size()) + ".json";
}

std::expected<void, IoError> remove_folder(const Layout &layout, const FolderRecord &folder, const RemoveHost &host) {
    auto wrote = write_folder_remove_journal(layout, folder);
    if (!wrote) {
        return wrote;
    }
    WS_KILL_POINT("folder-remove-journaled");
    if (host.folder_job) {
        auto job = host.folder_job(folder);
        if (!job) {
            return std::unexpected(job.error());
        }
    }
    WS_KILL_POINT("folder-remove-store-removed");
    if (folder.git && !folder.git->repo.empty()) {
        auto removed = remove_shadow_repo_of(shadow_repo(folder));
        if (!removed) {
            return removed;
        }
        std::error_code ec;
        std::filesystem::remove_all(git_view_path(folder), ec);
        if (ec) {
            return std::unexpected(IoError(ec.value(), "remove " + git_view_path(folder)));
        }
    }
    if (!host.snapshots_dir.empty()) {
        if (auto removed = remove_client_tree(host.snapshots_dir); !removed) {
            return std::unexpected(IoError(removed.error().errno_value, "folder " + folder.id + ": remove its snapshots: " +
                                                                            go_error_text(removed.error())));
        }
    }
    if (host.remove_view) {
        auto view = host.remove_view(folder);
        if (!view) {
            return std::unexpected(view.error());
        }
    }
    const std::string rec = record_path(layout, folder.id);
    std::error_code ec;
    if (std::filesystem::exists(rec, ec)) {
        std::filesystem::remove(rec, ec);
        if (ec) {
            return std::unexpected(IoError(ec.value()));
        }
    }
    WS_KILL_POINT("folder-remove-record-removed");
    // Before the journal: when this fails, the recovery finds the journal and
    // removes again.
    if (auto forgot = forget_folder(layout, folder.id); !forgot) {
        return forgot;
    }
    return remove_folder_remove_journal(layout, folder.id);
}

std::expected<std::string, IoError> restore_lost(const Layout &layout, FolderRecord &folder, std::string_view why,
                                                const RestoreHost &host) {
    FolderRestoreJournal journal;
    journal.why = std::string(why);
    auto wrote = write_folder_restore_journal(layout, folder.id, journal);
    if (!wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-restore-journaled");
    auto shadow = read_shadow_commit(folder, true);
    if (!shadow) {
        folder.lost = FolderLost{now_rfc3339(), shadow.error().to_string(), std::string(why)};
        auto gone = remove_folder_restore_journal(layout, folder.id);
        if (!gone) {
            return std::unexpected(gone.error());
        }
        return std::string("lost");
    }
    if (!host.prepare_view) {
        return std::unexpected(err_text("folder " + folder.id +
                                        ": restore view is the snapshotter, which is not this slice"));
    }
    auto prepared = host.prepare_view(folder);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }
    WS_KILL_POINT("folder-restore-view");
    FolderRestored restored;
    restored.at = now_rfc3339();
    restored.shadow = shadow->commit;
    restored.shadow_taken = restored.at;
    restored.old_base = folder.git ? folder.git->base : std::string();
    restored.base = folder.pending ? folder.pending->base : restored.old_base;
    restored.head = folder.git ? folder.git->head : std::string();
    restored.kept = {"tracked and untracked files, index, HEAD, branches and tags as of the shadow of " + restored.shadow_taken};
    restored.lost = {"build outputs (ignored files of the upper and the warm outputs of the old base's layers)",
                     "uncommitted edits made after the shadow of " + restored.shadow_taken};
    journal.restored = restored;
    auto saved = write_folder_restore_journal(layout, folder.id, journal);
    if (!saved) {
        return std::unexpected(saved.error());
    }
    WS_KILL_POINT("folder-restore-recorded");
    if (host.start_mount) {
        auto mounted = host.start_mount(folder);
        if (!mounted) {
            return std::unexpected(mounted.error());
        }
    }
    folder.restored = restored;
    auto gone = remove_folder_restore_journal(layout, folder.id);
    if (!gone) {
        return std::unexpected(gone.error());
    }
    return std::string("restored");
}

std::expected<ShadowCommit, IoError> read_shadow_commit(const FolderRecord &folder, bool lost_reason) {
    const std::string repo = shadow_repo(folder);
    struct stat st {};
    if (::stat(repo.c_str(), &st) != 0) {
        if (lost_reason) {
            const int err = errno;
            return std::unexpected(err_text("no shadow repository " + repo + " (stat " + repo + ": " +
                                            go_errno_text(err) + "): the folder was never shadowed"));
        }
        return std::unexpected(err_text("no shadow repository " + repo));
    }
    if (!lost_reason && !S_ISDIR(st.st_mode)) {
        return std::unexpected(err_text("no shadow repository " + repo));
    }
    const std::string ref = std::string(kShadowRefPrefix) + folder.id + "^{commit}";
    auto commit = shadow_git(repo, {"rev-parse", "--verify", "-q", ref});
    if (!commit || commit->empty()) {
        return std::unexpected(err_text("no shadow ref " + std::string(kShadowRefPrefix) + folder.id + " in " + repo));
    }
    auto body = shadow_git(repo, {"cat-file", "commit", *commit});
    if (!body) {
        return std::unexpected(err_text("shadow " + *commit + " unreadable: " + body.error().to_string()));
    }
    // SplitN(body, "\n\n", 3): headers, the subject, the record. The subject
    // itself contains no blank line; the record starts at the second one.
    const auto first_blank = body->find("\n\n");
    const auto blank = first_blank == std::string::npos ? std::string::npos : body->find("\n\n", first_blank + 2);
    if (blank == std::string::npos) {
        return std::unexpected(err_text("shadow " + *commit + ": its record does not parse"));
    }
    const auto nl = body->find('\n');
    std::string tree;
    {
        std::istringstream first(body->substr(0, nl));
        std::string tag;
        first >> tag >> tree;
        if (tag != "tree") {
            tree.clear();
        }
    }
    auto miss = shadow_git(repo, {"rev-list", "--objects", "--missing=print", *commit, "--"});
    if (!miss) {
        return std::unexpected(err_text("shadow " + *commit + " unreadable: " + miss.error().to_string()));
    }
    std::istringstream in(*miss);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '?') {
            return std::unexpected(err_text("shadow " + *commit + " unreadable: object " + line.substr(1) + " missing"));
        }
    }
    ShadowCommit out;
    out.commit = *commit;
    out.tree = tree;
    out.record_json = body->substr(blank + 2);
    if (!out.record_json.empty() && out.record_json.back() == '\n') {
        out.record_json.pop_back();
    }
    out.body = std::move(*body);
    return out;
}

std::expected<ShadowSnapshot, RestoreRefusal> read_restore_shadow(const FolderRecord &folder) {
    // Every refusal below Go's own, read off read_shadow_commit: readRestoreShadow
    // stats the repository, resolves the ref and reads the commit, and each
    // failure is one of its three sentences.
    auto shadow = read_shadow_commit(folder);
    if (!shadow) {
        return std::unexpected(RestoreRefusal{shadow.error().to_string()});
    }
    // The record's check is read_shadow_snapshot's, over the whole body: the
    // split, the JSON, the modes and the commit's tree (Go's WTree).
    return read_shadow_snapshot(shadow->commit, shadow->body);
}

} // namespace ws
