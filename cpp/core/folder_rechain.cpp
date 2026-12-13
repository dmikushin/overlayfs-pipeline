// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_rechain.hpp"

#include "core/json_go.hpp"

#include "core/folder_overlay.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/sysx.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>

namespace ws {
namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

std::string join_path(std::string left, std::string_view right) {
    if (right.empty()) {
        return left;
    }
    if (!left.empty() && left.back() != '/') {
        left.push_back('/');
    }
    left.append(right);
    return left;
}

std::string rfc3339_utc() {
    const auto now = ws::sysx::realtime_clock();
    std::time_t sec = static_cast<std::time_t>(now.sec);
    struct tm tm {};
    gmtime_r(&sec, &tm);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::vector<std::string> sorted_copy(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
}

json::Value strings_or_empty(const std::vector<std::string> &values) {
    return json::Value::strings(values);
}

bool file_exists(const std::string &path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

std::expected<void, IoError> write_bytes(const std::string &path, std::string_view bytes, mode_t mode) {
    auto parent = ovl::sys::stdfs::create_dir_all(path.substr(0, path.rfind('/')));
    if (!parent && path.find('/') != std::string::npos) {
        return std::unexpected(fail(parent.error(), "mkdir " + path));
    }
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        return std::unexpected(fail(errno, "open " + path));
    }
    std::size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            const int err = errno;
            ::close(fd);
            return std::unexpected(fail(err, "write " + path));
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    return {};
}

std::expected<std::string, IoError> read_bytes(const std::string &path) {
    auto data = ovl::sys::stdfs::read(path);
    if (!data) {
        return std::unexpected(fail(data.error(), "read " + path));
    }
    return std::string(reinterpret_cast<const char *>(data->data()), data->size());
}

std::string upper_of(const FolderRecord &record) { return join_path(record.store, "upper"); }
std::string work_of(const FolderRecord &record) { return join_path(record.store, "work"); }
std::string scratch_of(const FolderRecord &record) { return join_path(record.store, "scratch"); }
std::string plan_dir(const FolderRecord &record) { return join_path(record.store, "rechain-plan"); }

std::string git_view_of(const FolderRecord &record) {
    // Dir(Dir(repo))/gitviews/<id>.git (folder_gitview.go gitView).
    const auto slash = record.git->repo.rfind('/');
    const std::string parent = slash == std::string::npos ? std::string() : record.git->repo.substr(0, slash);
    const auto slash2 = parent.rfind('/');
    const std::string grand = slash2 == std::string::npos ? std::string() : parent.substr(0, slash2);
    return join_path(join_path(grand, "gitviews"), record.id + ".git");
}

std::string shadow_repo_of(const FolderRecord &record) {
    const auto slash = record.git->repo.rfind('/');
    const std::string parent = slash == std::string::npos ? std::string() : record.git->repo.substr(0, slash);
    const auto slash2 = parent.rfind('/');
    const std::string grand = slash2 == std::string::npos ? std::string() : parent.substr(0, slash2);
    return join_path(join_path(grand, "shadows"), record.id + ".git");
}

using GitOut = RechainGitOut;

} // namespace

// R13: every git and unshare the rechain runs (folder_rechain_go.go's
// sessionCommand at 71, 679 and 894) goes through here, so tests can drive
// the real call path with a program of their choosing.
std::expected<RechainGitOut, IoError> rechain_git_capture(const std::string &program, const std::vector<std::string> &args,
                                                   const std::vector<std::pair<std::string, std::string>> &env,
                                                   std::string_view input, std::string_view cwd) {
    // In a session of its own: ovl::sys::spawn_piped does not call setsid and
    // the fork is not edited (R9), so spawn_piped_session is used.
    auto spawned = sysx::spawn_piped_session(program, args, env, cwd);
    if (!spawned) {
        return std::unexpected(fail(spawned.error(), "spawn " + program));
    }
    if (!input.empty()) {
        std::size_t off = 0;
        while (off < input.size()) {
            const ssize_t n = ::write(spawned->stdin_write.as_raw_fd(), input.data() + off, input.size() - off);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                break;
            }
            off += static_cast<std::size_t>(n);
        }
    }
    spawned->stdin_write = ovl::sys::UniqueFd();
    GitOut result;
    const int out_fd = spawned->stdout_read.as_raw_fd();
    const int err_fd = spawned->stderr_read.as_raw_fd();
    ::fcntl(out_fd, F_SETFL, O_NONBLOCK);
    ::fcntl(err_fd, F_SETFL, O_NONBLOCK);
    bool out_eof = false;
    bool err_eof = false;
    while (!out_eof || !err_eof) {
        pollfd pfds[2] = {};
        nfds_t n = 0;
        int out_i = -1;
        int err_i = -1;
        if (!out_eof) {
            out_i = static_cast<int>(n);
            pfds[n++] = pollfd{.fd = out_fd, .events = POLLIN, .revents = 0};
        }
        if (!err_eof) {
            err_i = static_cast<int>(n);
            pfds[n++] = pollfd{.fd = err_fd, .events = POLLIN, .revents = 0};
        }
        const int pr = ::poll(pfds, n, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(fail(errno, "poll " + program));
        }
        auto take = [&](int index, int fd, std::string &into, bool &eof) {
            if (index < 0 || (pfds[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                return;
            }
            char buf[4096];
            const ssize_t got = ::read(fd, buf, sizeof buf);
            if (got > 0) {
                into.append(buf, static_cast<std::size_t>(got));
            } else if (got == 0 || (got < 0 && errno != EINTR)) {
                eof = true;
            }
        };
        take(out_i, out_fd, result.out, out_eof);
        take(err_i, err_fd, result.err, err_eof);
    }
    auto waited = ovl::sys::wait(spawned->pid);
    if (!waited) {
        return std::unexpected(fail(waited.error(), "wait " + program));
    }
    result.code = *waited;
    return result;
}

namespace {

std::string trim(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

struct Runner {
    FolderRecord record;
    std::string fuse;
    std::string mode;
    std::string store;
    std::vector<std::string> old_lowers;
    std::vector<std::string> next_lowers;
    std::string base;

    std::string scratch() const { return scratch_of(record); }
    std::string plan() const { return plan_dir(record); }
    std::string view() const { return git_view_of(record); }

    std::vector<std::pair<std::string, std::string>> git_env(const std::string &obj, const std::string &work,
                                                             const std::string &index) const {
        std::string alts = join_path(view(), "objects");
        if (!store.empty()) {
            alts.push_back(':');
            alts += store;
        }
        if (record.git && !record.git->canonical.empty()) {
            alts.push_back(':');
            alts += join_path(record.git->canonical, "objects");
        }
        if (record.git && !record.git->sent_objects.empty()) {
            alts.push_back(':');
            alts += join_path(record.git->sent_objects, "objects");
        }
        std::vector<std::pair<std::string, std::string>> env = {
            {"GIT_DIR", view()},
            {"GIT_CONFIG_GLOBAL", "/dev/null"},
            {"GIT_CONFIG_SYSTEM", "/dev/null"},
            {"GIT_CONFIG_NOSYSTEM", "1"},
            {"GIT_OPTIONAL_LOCKS", "0"},
            {"GIT_AUTHOR_NAME", "overlayfs-pipeline"},
            {"GIT_AUTHOR_EMAIL", "overlayfs-pipeline@localhost"},
            {"GIT_COMMITTER_NAME", "overlayfs-pipeline"},
            {"GIT_COMMITTER_EMAIL", "overlayfs-pipeline@localhost"},
            {"GIT_ALTERNATE_OBJECT_DIRECTORIES", alts},
            {"GIT_NO_LAZY_FETCH", "1"},
            {"GIT_NO_REPLACE_OBJECTS", "1"},
        };
        if (!obj.empty()) {
            env.emplace_back("GIT_OBJECT_DIRECTORY", obj);
        }
        if (!work.empty()) {
            env.emplace_back("GIT_WORK_TREE", work);
        }
        if (!index.empty()) {
            env.emplace_back("GIT_INDEX_FILE", index);
        }
        return env;
    }

    std::vector<std::string> git_args(const std::vector<std::string> &args) const {
        std::vector<std::string> out = {"-c", "core.hooksPath=" + record.git->empty_hooks,
                                        "-c", "core.fsmonitor=false",
                                        "-c", "safe.directory=*",
                                        "-c", "protocol.allow=never"};
        out.insert(out.end(), args.begin(), args.end());
        return out;
    }

    std::expected<GitOut, IoError> git(const std::string &work, const std::string &obj, const std::vector<std::string> &args,
                                       std::string_view input = {}) const {
        const auto env = git_env(obj, work, "");
        if (work.empty()) {
            return rechain_git_capture("git", git_args(args), env, input, "/");
        }
        // noSymFollow(work) then git. The shell's $0 is the mountpoint.
        std::vector<std::string> wrapped = {"--map-root-user", "--mount", "--", "/bin/sh", "-c",
                                            "mount --bind -o ro,nosymfollow \"$0\" \"$0\" && exec \"$@\"", work, "git"};
        auto more = git_args(args);
        wrapped.insert(wrapped.end(), more.begin(), more.end());
        return rechain_git_capture("/usr/bin/unshare", wrapped, env, input, "/");
    }

    std::expected<std::string, IoError> git_ok(const std::string &work, const std::string &obj,
                                               const std::vector<std::string> &args) const {
        auto ran = git(work, obj, args);
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (ran->code != 0) {
            return std::unexpected(fail(EIO, "folder " + record.id + ": git " + args[0] + ": exit " +
                                                 std::to_string(ran->code) + ": " + trim(ran->err)));
        }
        return trim(ran->out);
    }
};

struct Plan {
    std::string mode;
    std::string head_before;
    std::string base;
    std::string head;
    std::string t_tree;
    std::string index_tree;
    struct Entry {
        std::string path;
        std::string old_mode;
        std::string mode;
        std::string blob;
        std::string status;
    };
    std::vector<Entry> entries;
    std::vector<std::string> gitlinks;
    std::vector<std::string> conflicts;
};

std::expected<std::vector<Plan::Entry>, IoError> parse_diff(const std::string &raw) {
    std::vector<Plan::Entry> out;
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t a = raw.find('\0', i);
        if (a == std::string::npos) {
            break;
        }
        const std::size_t b = raw.find('\0', a + 1);
        const std::string meta = raw.substr(i, a - i);
        const std::string path = raw.substr(a + 1, (b == std::string::npos ? raw.size() : b) - (a + 1));
        i = b == std::string::npos ? raw.size() : b + 1;
        if (meta.empty()) {
            continue;
        }
        std::string fields_src = meta[0] == ':' ? meta.substr(1) : meta;
        std::vector<std::string> fields;
        std::size_t start = 0;
        while (start < fields_src.size()) {
            const std::size_t sp = fields_src.find(' ', start);
            if (sp == std::string::npos) {
                fields.push_back(fields_src.substr(start));
                break;
            }
            if (sp > start) {
                fields.push_back(fields_src.substr(start, sp - start));
            }
            start = sp + 1;
        }
        if (fields.size() != 5) {
            return std::unexpected(fail(EINVAL, "diff-tree record " + meta));
        }
        out.push_back(Plan::Entry{path, fields[0], fields[1], fields[3], fields[4]});
    }
    return out;
}

bool contains_mode(const std::string &mode, const char *needle) { return mode.find(needle) != std::string::npos; }

struct Mounted {
    std::string path;
    ~Mounted() {
        if (!path.empty()) {
            (void)unmount_quiet(path);
        }
    }
};

std::expected<std::string, IoError> masked(const Runner &runner, const std::vector<std::string> &lowers) {
    auto mask = overlay_gitfile_mask(upper_of(runner.record), runner.view(), runner.scratch(), runner.record.build_dirs);
    if (!mask) {
        return std::unexpected(mask.error());
    }
    std::vector<std::string> all;
    if (!mask->empty()) {
        all.push_back(*mask);
    }
    all.push_back(upper_of(runner.record));
    all.insert(all.end(), lowers.begin(), lowers.end());
    std::string joined;
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (i != 0) {
            joined.push_back(':');
        }
        joined += all[i];
    }
    return joined;
}

std::expected<std::pair<std::string, std::vector<std::string>>, IoError>
merge_trees(const Runner &runner, const std::string &obj, const std::string &base, const std::string &ours,
            const std::string &theirs) {
    auto ran = runner.git("", obj, {"merge-tree", "--write-tree", "--name-only", "--merge-base=" + base, ours, theirs});
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (ran->code != 0 && ran->code != 1) {
        return std::unexpected(fail(EIO, "folder " + runner.record.id + ": git merge-tree: " + trim(ran->err)));
    }
    std::string tree;
    std::vector<std::string> conflicts;
    std::istringstream lines(ran->out);
    std::string line;
    if (!std::getline(lines, line) || trim(line).empty()) {
        return std::unexpected(fail(EIO, "folder " + runner.record.id + ": merge-tree printed no tree"));
    }
    tree = trim(line);
    while (std::getline(lines, line)) {
        if (line.empty() || line == "\r") {
            break;
        }
        conflicts.push_back(trim(line));
    }
    if (ran->code != 0 && conflicts.empty()) {
        std::istringstream err_lines(ran->err);
        while (std::getline(err_lines, line)) {
            const auto in = line.find(" in ");
            if (line.rfind("CONFLICT ", 0) == 0 && in != std::string::npos) {
                conflicts.push_back(trim(line.substr(in + 4)));
            }
        }
    }
    std::sort(conflicts.begin(), conflicts.end());
    conflicts.erase(std::unique(conflicts.begin(), conflicts.end()), conflicts.end());
    if (ran->code != 0 && conflicts.empty()) {
        return std::unexpected(fail(EIO, "folder " + runner.record.id + ": merge-tree conflict output has no paths"));
    }
    return std::pair<std::string, std::vector<std::string>>{tree, conflicts};
}

std::expected<Plan, IoError> make_plan(const Runner &runner) {
    const std::string tmp = runner.plan() + ".tmp";
    auto removed = ovl::sys::stdfs::remove_dir_all(tmp);
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(fail(removed.error(), "remove " + tmp));
    }
    auto made = ovl::sys::stdfs::create_dir_all(join_path(tmp, "objects/info"));
    if (!made) {
        return std::unexpected(fail(made.error(), "mkdir plan objects"));
    }
    const std::string view = join_path(runner.scratch(), "view");
    auto view_dir = ovl::sys::stdfs::create_dir_all(view);
    if (!view_dir) {
        return std::unexpected(fail(view_dir.error(), "mkdir view"));
    }
    auto lower = masked(runner, runner.old_lowers);
    if (!lower) {
        return std::unexpected(lower.error());
    }
    auto mounted = mount_view(runner.fuse, view, "lowerdir=" + *lower);
    if (!mounted) {
        return std::unexpected(mounted.error());
    }
    Mounted guard{view};
    const std::string obj = join_path(tmp, "objects");
    auto head = runner.git(view, obj, {"rev-parse", "--verify", "HEAD^{commit}"});
    if (!head) {
        return std::unexpected(head.error());
    }
    if (head->code != 0) {
        if (runner.mode == "rechain") {
            return std::unexpected(fail(
                ENOENT,
                "waiting: objects of HEAD or the index: not in the service's repositories (the shadow repository, the canonical objects); the engine does not read the client's object store, so the folder waits for its next request, whose pack delivers them (ruling F8)"));
        }
        return std::unexpected(fail(EIO, trim(head->err)));
    }
    const std::string h = trim(head->out);
    auto ht = runner.git_ok(view, obj, {"rev-parse", "HEAD^{tree}"});
    if (!ht) {
        return std::unexpected(ht.error());
    }
    Plan plan;
    plan.mode = runner.mode;
    plan.head_before = h;
    plan.base = runner.base;
    std::string shown;
    std::string target;
    if (runner.mode == "rechain") {
        const std::string idx = join_path(runner.scratch(), "index");
        auto index_bytes = ovl::sys::stdfs::read(join_path(runner.view(), "index"));
        if (index_bytes) {
            auto wrote = write_bytes(idx, std::string(reinterpret_cast<const char *>(index_bytes->data()), index_bytes->size()), 0600);
            if (!wrote) {
                return std::unexpected(wrote.error());
            }
        }
        auto env = runner.git_env(obj, view, idx);
        auto run = [&](const std::vector<std::string> &args) -> std::expected<std::string, IoError> {
            auto ran = rechain_git_capture("git", runner.git_args(args), env, {}, "/");
            if (!ran) {
                return std::unexpected(ran.error());
            }
            if (ran->code != 0) {
                return std::unexpected(fail(EIO, trim(ran->err)));
            }
            return trim(ran->out);
        };
        if (!file_exists(join_path(runner.view(), "index"))) {
            auto read_tree = run({"read-tree", "HEAD"});
            if (!read_tree) {
                return std::unexpected(read_tree.error());
            }
        }
        auto it = run({"write-tree"});
        if (!it) {
            return std::unexpected(it.error());
        }
        auto added = run({"add", "-A"});
        if (!added) {
            return std::unexpected(added.error());
        }
        auto wt = run({"write-tree"});
        if (!wt) {
            return std::unexpected(wt.error());
        }
        auto index_commit = runner.git_ok("", obj, {"commit-tree", *it, "-p", h, "-m", "folder rechain: index"});
        if (!index_commit) {
            return std::unexpected(index_commit.error());
        }
        auto work_commit = runner.git_ok("", obj, {"commit-tree", *wt, "-p", h, "-m", "folder rechain: working tree"});
        if (!work_commit) {
            return std::unexpected(work_commit.error());
        }
        auto merged = merge_trees(runner, obj, runner.record.git->base, h, runner.base);
        if (!merged) {
            return std::unexpected(merged.error());
        }
        auto merge_commit = runner.git_ok("", obj, {"commit-tree", merged->first, "-p", h, "-p", runner.base, "-m",
                                                    "folder rechain onto " + runner.base});
        if (!merge_commit) {
            return std::unexpected(merge_commit.error());
        }
        auto work_merge = merge_trees(runner, obj, *ht, *merge_commit, *work_commit);
        if (!work_merge) {
            return std::unexpected(work_merge.error());
        }
        auto index_merge = merge_trees(runner, obj, *ht, *merge_commit, *index_commit);
        if (!index_merge) {
            return std::unexpected(index_merge.error());
        }
        plan.head = *merge_commit;
        plan.t_tree = work_merge->first;
        plan.index_tree = index_merge->first;
        plan.conflicts = work_merge->second;
        plan.conflicts.insert(plan.conflicts.end(), merged->second.begin(), merged->second.end());
        std::sort(plan.conflicts.begin(), plan.conflicts.end());
        plan.conflicts.erase(std::unique(plan.conflicts.begin(), plan.conflicts.end()), plan.conflicts.end());
        shown = *wt;
        target = plan.t_tree;
    } else {
        auto tree = runner.git_ok("", obj, {"rev-parse", runner.base + "^{tree}"});
        if (!tree) {
            return std::unexpected(tree.error());
        }
        plan.head = runner.base;
        plan.t_tree = *tree;
        plan.index_tree = *tree;
        shown = *ht;
        target = plan.t_tree;
    }
    auto diff = runner.git(view, obj, {"diff-tree", "-r", "-z", "--no-renames", shown, target});
    if (!diff || diff->code != 0) {
        return std::unexpected(diff ? fail(EIO, trim(diff->err)) : diff.error());
    }
    auto entries = parse_diff(diff->out);
    if (!entries) {
        return std::unexpected(entries.error());
    }
    plan.entries = std::move(*entries);
    for (const auto &entry : plan.entries) {
        if (contains_mode(entry.old_mode, "160000") || contains_mode(entry.mode, "160000")) {
            plan.gitlinks.push_back(entry.path);
        }
    }
    std::vector<OverlayPutEntry> puts;
    for (const auto &entry : plan.entries) {
        if (!contains_mode(entry.old_mode, "160000") && !contains_mode(entry.mode, "160000")) {
            puts.push_back(OverlayPutEntry{entry.path, contains_mode(entry.old_mode, "120000") || contains_mode(entry.mode, "120000")});
        }
    }
    auto checked = check_puts(upper_of(runner.record), puts);
    if (!checked) {
        return std::unexpected(checked.error());
    }
    std::vector<json::Value> entry_values;
    for (const auto &entry : plan.entries) {
        entry_values.push_back(json::Value::object({
            {"path", json::Value::string(entry.path)},
            {"old_mode", json::Value::string(entry.old_mode)},
            {"mode", json::Value::string(entry.mode)},
            {"blob", json::Value::string(entry.blob)},
            {"status", json::Value::string(entry.status)},
        }));
    }
    std::vector<std::pair<std::string, json::Value>> doc = {
        {"mode", json::Value::string(plan.mode)},
        {"head_before", json::Value::string(plan.head_before)},
        {"base", json::Value::string(plan.base)},
        {"head", json::Value::string(plan.head)},
        {"T_tree", json::Value::string(plan.t_tree)},
        {"index_tree", json::Value::string(plan.index_tree)},
        {"entries", json::Value::array(std::move(entry_values))},
    };
    if (!plan.gitlinks.empty()) {
        doc.emplace_back("gitlinks", json::Value::strings(plan.gitlinks));
    }
    if (!plan.conflicts.empty()) {
        doc.emplace_back("conflicts", json::Value::strings(plan.conflicts));
    }
    auto wrote = write_bytes(join_path(tmp, "plan.json"), json::Value::object(doc).dump(), 0600);
    if (!wrote) {
        return std::unexpected(wrote.error());
    }
    if (::rename(tmp.c_str(), runner.plan().c_str()) != 0) {
        return std::unexpected(fail(errno, "rename plan"));
    }
    return plan;
}

std::expected<Plan, IoError> load_plan(const std::string &path) {
    auto text = read_bytes(path);
    if (!text) {
        return std::unexpected(text.error());
    }
    auto parsed = json::parse(*text);
    if (!parsed) {
        return std::unexpected(fail(EINVAL, parsed.error()));
    }
    Plan plan;
    auto take = [&](const char *key) {
        const json::Value *field = parsed->field(key);
        return field && !field->is_null() ? field->str() : std::string();
    };
    plan.mode = take("mode");
    plan.head_before = take("head_before");
    plan.base = take("base");
    plan.head = take("head");
    plan.t_tree = take("T_tree");
    plan.index_tree = take("index_tree");
    if (const json::Value *entries = parsed->field("entries")) {
        for (const json::Value &entry : entries->array()) {
            Plan::Entry item;
            item.path = entry.field("path") ? entry.field("path")->str() : "";
            item.old_mode = entry.field("old_mode") ? entry.field("old_mode")->str() : "";
            item.mode = entry.field("mode") ? entry.field("mode")->str() : "";
            item.blob = entry.field("blob") ? entry.field("blob")->str() : "";
            item.status = entry.field("status") ? entry.field("status")->str() : "";
            plan.entries.push_back(std::move(item));
        }
    }
    if (const json::Value *links = parsed->field("gitlinks")) {
        for (const json::Value &item : links->array()) {
            plan.gitlinks.push_back(item.str());
        }
    }
    if (const json::Value *conflicts = parsed->field("conflicts")) {
        for (const json::Value &item : conflicts->array()) {
            plan.conflicts.push_back(item.str());
        }
    }
    return plan;
}

std::expected<void, IoError> empty_dir(const std::string &dir) {
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return std::unexpected(fail(entries.error(), "read " + dir));
    }
    for (const auto &entry : *entries) {
        if (entry.ok() && S_ISDIR(entry.metadata->st_mode)) {
            auto removed = ovl::sys::stdfs::remove_dir_all(entry.path);
            if (!removed) {
                return std::unexpected(fail(removed.error(), "remove " + entry.path));
            }
        } else {
            auto removed = ovl::sys::stdfs::remove_file(entry.path);
            if (!removed && removed.error() != ENOENT) {
                return std::unexpected(fail(removed.error(), "remove " + entry.path));
            }
        }
    }
    return {};
}

std::expected<void, IoError> remove_nofollow(const std::string &root, const std::string &rel) {
    auto parts = split_rel(rel);
    if (!parts || parts->empty()) {
        return parts ? std::unexpected(fail(EINVAL, "empty path")) : std::unexpected(parts.error());
    }
    std::string parent = root;
    for (std::size_t i = 0; i + 1 < parts->size(); ++i) {
        parent = join_path(parent, (*parts)[i]);
    }
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return {};
        }
        return std::unexpected(fail(errno, "open " + parent));
    }
    if (::unlinkat(fd, parts->back().c_str(), 0) != 0 && errno != ENOENT) {
        const int err = errno;
        ::close(fd);
        return std::unexpected(fail(err, "unlink " + rel));
    }
    ::close(fd);
    return {};
}

std::expected<void, IoError> copy_objects(const std::string &src, const std::string &dst) {
    if (!file_exists(src)) {
        return {};
    }
    std::vector<std::string> stack{src};
    while (!stack.empty()) {
        const std::string dir = stack.back();
        stack.pop_back();
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) {
            return std::unexpected(fail(entries.error(), "read " + dir));
        }
        for (const auto &entry : *entries) {
            if (!entry.ok()) {
                continue;
            }
            std::string rel = entry.path.substr(src.size());
            if (!rel.empty() && rel.front() == '/') {
                rel.erase(rel.begin());
            }
            if (rel == "info" || rel.rfind("info/", 0) == 0 || rel.find("incoming-") != std::string::npos) {
                continue;
            }
            if (S_ISDIR(entry.metadata->st_mode)) {
                auto made = ovl::sys::stdfs::create_dir_all(join_path(dst, rel));
                if (!made) {
                    return std::unexpected(fail(made.error(), "mkdir " + rel));
                }
                stack.push_back(entry.path);
                continue;
            }
            if (file_exists(join_path(dst, rel))) {
                continue;
            }
            auto data = ovl::sys::stdfs::read(entry.path);
            if (!data) {
                return std::unexpected(fail(data.error(), "read " + entry.path));
            }
            auto wrote = atomic_write(join_path(dst, rel), std::string(reinterpret_cast<const char *>(data->data()), data->size()));
            if (!wrote) {
                return std::unexpected(wrote.error());
            }
        }
    }
    return {};
}

std::expected<void, IoError> ensure_shadow_repo(const FolderRecord &record) {
    const std::string repo = shadow_repo_of(record);
    if (file_exists(repo)) {
        return {};
    }
    const std::string tmp = repo + ".tmp-" + std::to_string(ws::sysx::get_pid());
    auto made = ovl::sys::stdfs::create_dir_all(repo.substr(0, repo.rfind('/')));
    if (!made) {
        return std::unexpected(fail(made.error(), "mkdir shadows"));
    }
    auto init = rechain_git_capture("git", {"init", "-q", "--bare", tmp},
                            {{"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", "/dev/null"}}, {}, "/");
    if (!init || init->code != 0) {
        return std::unexpected(fail(EIO, "git init shadow: " + (init ? trim(init->err) : init.error().to_string())));
    }
    auto alt = write_bytes(join_path(tmp, "objects/info/alternates"), join_path(record.git->canonical, "objects") + "\n", 0600);
    if (!alt) {
        return alt;
    }
    auto cfg = rechain_git_capture("git", {"--git-dir=" + tmp, "config", "gc.auto", "0"},
                           {{"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", "/dev/null"}}, {}, "/");
    if (!cfg || cfg->code != 0) {
        return std::unexpected(fail(EIO, "git config shadow"));
    }
    ::chmod(tmp.c_str(), 0700);
    if (::rename(tmp.c_str(), repo.c_str()) != 0 && !file_exists(repo)) {
        return std::unexpected(fail(errno, "rename shadow"));
    }
    return {};
}

std::expected<void, IoError> build_git_view(const FolderRecord &record) {
    auto shadow = ensure_shadow_repo(record);
    if (!shadow) {
        return shadow;
    }
    const std::string view = git_view_of(record);
    auto parent = ovl::sys::stdfs::create_dir_all(view.substr(0, view.rfind('/')));
    if (!parent) {
        return std::unexpected(fail(parent.error(), "mkdir gitviews"));
    }
    auto removed = ovl::sys::stdfs::remove_dir_all(view);
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(fail(removed.error(), "remove view"));
    }
    auto made = ovl::sys::stdfs::create_dir_all(join_path(view, "objects/info"));
    if (!made) {
        return std::unexpected(fail(made.error(), "mkdir view objects"));
    }
    auto made_refs = ovl::sys::stdfs::create_dir_all(join_path(view, "refs/heads"));
    if (!made_refs) {
        return std::unexpected(fail(made_refs.error(), "mkdir refs"));
    }
    for (const char *name : {"HEAD", "index", "packed-refs", "config"}) {
        auto data = ovl::sys::stdfs::read(join_path(record.git->repo, name));
        if (!data) {
            continue;
        }
        auto wrote = write_bytes(join_path(view, name),
                                 std::string(reinterpret_cast<const char *>(data->data()), data->size()), 0600);
        if (!wrote) {
            return wrote;
        }
    }
    const std::string config =
        "[core]\n\trepositoryformatversion = 0\n\tfilemode = true\n\tbare = false\n\tlogallrefupdates = true\n\thooksPath = " +
        record.git->empty_hooks + "\n\tfsmonitor = false\n[gc]\n\tauto = 0\n[submodule]\n\tactive = .\n";
    auto cfg = write_bytes(join_path(view, "config"), config, 0600);
    if (!cfg) {
        return cfg;
    }
    auto alt = write_bytes(join_path(view, "objects/info/alternates"), join_path(shadow_repo_of(record), "objects") + "\n", 0600);
    if (!alt) {
        return alt;
    }
    return {};
}

std::expected<void, IoError> sync_back(const FolderRecord &record) {
    const std::string view = git_view_of(record);
    for (const char *name : {"HEAD", "index"}) {
        auto want = ovl::sys::stdfs::read(join_path(view, name));
        if (!want) {
            continue;
        }
        auto wrote = atomic_write(join_path(record.git->repo, name),
                                  std::string(reinterpret_cast<const char *>(want->data()), want->size()));
        if (!wrote) {
            return std::unexpected(wrote.error());
        }
    }
    return copy_objects(join_path(view, "objects"), join_path(record.git->repo, "objects"));
}

std::expected<std::vector<std::string>, IoError> ignored_paths(const Runner &runner, const std::vector<std::string> &paths,
                                                              const std::string &mnt) {
    if (paths.empty()) {
        return std::vector<std::string>{};
    }
    std::string input;
    for (const std::string &path : paths) {
        input += path;
        input.push_back('\0');
    }
    // check-ignore in Go does not go through noSymFollow; GIT_WORK_TREE is the mount.
    auto env = runner.git_env("", mnt, "");
    auto ran = rechain_git_capture("git", runner.git_args({"check-ignore", "--stdin", "-z"}), env, input, "/");
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (ran->code == 1) {
        return std::vector<std::string>{};
    }
    if (ran->code != 0) {
        return std::unexpected(fail(EIO, trim(ran->err)));
    }
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < ran->out.size()) {
        const std::size_t nul = ran->out.find('\0', start);
        const std::string item = ran->out.substr(start, nul == std::string::npos ? std::string::npos : nul - start);
        if (!item.empty()) {
            out.push_back(item);
        }
        if (nul == std::string::npos) {
            break;
        }
        start = nul + 1;
    }
    return sorted_copy(std::move(out));
}

std::expected<RechainReport, IoError> rechain_apply(const Runner &runner, const Plan &plan) {
    auto emptied = empty_dir(work_of(runner.record));
    if (!emptied) {
        return std::unexpected(emptied.error());
    }
    const std::string obj = join_path(runner.plan(), "objects");
    std::vector<std::string> written;
    std::vector<std::string> deleted;
    std::vector<std::string> skipped;
    for (std::size_t n = 0; n < plan.entries.size(); ++n) {
        const auto &entry = plan.entries[n];
        if (contains_mode(entry.old_mode, "160000") || contains_mode(entry.mode, "160000")) {
            skipped.push_back(entry.path);
            continue;
        }
        const bool link = contains_mode(entry.old_mode, "120000") || contains_mode(entry.mode, "120000");
        std::expected<void, IoError> put = std::unexpected(fail(0, ""));
        if (entry.status == "D") {
            put = overlay_put(upper_of(runner.record), runner.next_lowers, entry.path, "absent", "", 0, link);
            deleted.push_back(entry.path);
        } else {
            auto blob_run = runner.git("", obj, {"cat-file", "blob", entry.blob});
            if (!blob_run || blob_run->code != 0) {
                return std::unexpected(blob_run ? fail(EIO, trim(blob_run->err)) : blob_run.error());
            }
            const std::string &blob = blob_run->out;
            std::string kind = "file";
            uint32_t mode = 0644;
            if (entry.mode == "120000") {
                kind = "symlink";
            } else if (entry.mode == "100755") {
                mode = 0755;
            }
            // cat-file prints the blob plus a newline? git cat-file blob does NOT add a newline.
            put = overlay_put(upper_of(runner.record), runner.next_lowers, entry.path, kind, blob, mode, link);
            written.push_back(entry.path);
        }
        if (!put) {
            return std::unexpected(put.error());
        }
        if (n == plan.entries.size() / 2) {
            WS_KILL_POINT("folder-applying");
        }
    }
    const std::string mnt = join_path(runner.scratch(), "mnt");
    auto mnt_dir = ovl::sys::stdfs::create_dir_all(mnt);
    if (!mnt_dir) {
        return std::unexpected(fail(mnt_dir.error(), "mkdir mnt"));
    }
    std::string lower;
    for (std::size_t i = 0; i < runner.next_lowers.size(); ++i) {
        if (i != 0) {
            lower.push_back(':');
        }
        lower += runner.next_lowers[i];
    }
    auto mounted = mount_view(runner.fuse, mnt, "lowerdir=" + lower + ",upperdir=" + upper_of(runner.record) + ",workdir=" + work_of(runner.record));
    if (!mounted) {
        return std::unexpected(mounted.error());
    }
    Mounted guard{mnt};
    auto files_for_ignore = upper_files(upper_of(runner.record));
    if (!files_for_ignore) {
        return std::unexpected(files_for_ignore.error());
    }
    auto ignored = ignored_paths(runner, *files_for_ignore, mnt);
    guard.path.clear();
    auto unmounted = unmount_quiet(mnt);
    if (!unmounted) {
        return std::unexpected(unmounted.error());
    }
    if (!ignored) {
        return std::unexpected(ignored.error());
    }
    auto copied = copy_objects(obj, join_path(runner.view(), "objects"));
    if (!copied) {
        return std::unexpected(copied.error());
    }
    auto updated = runner.git_ok("", "", {"update-ref", "--no-deref", "-m", "folder " + runner.mode + " onto " + runner.base, "HEAD", plan.head});
    if (!updated) {
        return std::unexpected(updated.error());
    }
    auto read_tree = runner.git_ok("", "", {"read-tree", plan.index_tree});
    if (!read_tree) {
        return std::unexpected(read_tree.error());
    }
    WS_KILL_POINT("folder-written");
    std::vector<std::string> deleted_build;
    std::vector<std::string> dropped;
    uint64_t bytes = 0;
    if (runner.mode == "rechain") {
        for (const std::string &path : build_outputs(*ignored, runner.record.build_dirs, runner.record.ignored_work)) {
            struct stat st {};
            if (::lstat(join_path(upper_of(runner.record), path).c_str(), &st) == 0) {
                bytes += static_cast<uint64_t>(st.st_size);
            }
            auto removed = remove_nofollow(upper_of(runner.record), path);
            if (!removed) {
                return std::unexpected(removed.error());
            }
            deleted_build.push_back(path);
        }
        auto files = upper_files(upper_of(runner.record));
        if (!files) {
            return std::unexpected(files.error());
        }
        for (const std::string &path : *files) {
            auto low = lower_shown(upper_of(runner.record), runner.next_lowers, path);
            if (!low) {
                return std::unexpected(low.error());
            }
            if (!low->empty()) {
                auto same = same_as_lower(upper_of(runner.record), path, *low);
                if (!same) {
                    return std::unexpected(same.error());
                }
                if (*same) {
                    auto removed = remove_nofollow(upper_of(runner.record), path);
                    if (!removed) {
                        return std::unexpected(removed.error());
                    }
                    dropped.push_back(path);
                }
            }
        }
    }
    std::set<std::string> skip(ignored->begin(), ignored->end());
    auto touched = touch_upper_files(upper_of(runner.record), skip);
    if (!touched) {
        return std::unexpected(touched.error());
    }
    WS_KILL_POINT("folder-applied");
    return rechain_report(std::move(written), std::move(deleted), std::move(skipped), std::move(deleted_build),
                          std::move(dropped), std::move(*touched), bytes);
}

json::Value git_json(const FolderGit &git) {
    std::vector<std::pair<std::string, json::Value>> fields = {
        {"base", json::Value::string(git.base)},
        {"gen_commit", json::Value::string(git.gen_commit)},
        {"head", json::Value::string(git.head)},
        {"repo", json::Value::string(git.repo)},
        {"empty_hooks", json::Value::string(git.empty_hooks)},
        {"canonical", json::Value::string(git.canonical)},
        {"rechains", json::Value::integer(git.rechains)},
    };
    if (!git.conflicts.empty()) {
        fields.emplace_back("conflicts", json::Value::strings(git.conflicts));
    }
    if (git.cleaned) {
        fields.emplace_back("cleaned", json::Value::object({{"base", json::Value::string(git.cleaned->base)},
                                                            {"files", json::Value::integer(git.cleaned->files)},
                                                            {"bytes", json::Value::integer(git.cleaned->bytes)}}));
    }
    if (git.waiting_rechain) {
        fields.emplace_back("waiting_rechain", json::Value::object({{"at", json::Value::string(git.waiting_rechain->at)},
                                                                    {"reason", json::Value::string(git.waiting_rechain->reason)},
                                                                    {"base", json::Value::string(git.waiting_rechain->base)}}));
    }
    return json::Value::object(std::move(fields));
}

FolderGit git_from(const json::Value &value) {
    FolderGit git;
    auto str = [&](const char *key) {
        const json::Value *field = value.field(key);
        return field && field->kind() == json::Value::Kind::String ? field->str() : std::string();
    };
    git.base = str("base");
    git.gen_commit = str("gen_commit");
    git.head = str("head");
    git.repo = str("repo");
    git.empty_hooks = str("empty_hooks");
    git.canonical = str("canonical");
    if (const json::Value *n = value.field("rechains")) {
        git.rechains = n->integer();
    }
    if (const json::Value *conflicts = value.field("conflicts")) {
        for (const json::Value &item : conflicts->array()) {
            git.conflicts.push_back(item.str());
        }
    }
    if (const json::Value *cleaned = value.field("cleaned")) {
        FolderCleaned item;
        item.base = cleaned->field("base") ? cleaned->field("base")->str() : "";
        item.files = cleaned->field("files") ? cleaned->field("files")->integer() : 0;
        item.bytes = cleaned->field("bytes") ? cleaned->field("bytes")->integer() : 0;
        git.cleaned = item;
    }
    if (const json::Value *waiting = value.field("waiting_rechain")) {
        FolderWaiting item;
        item.at = waiting->field("at") ? waiting->field("at")->str() : "";
        item.reason = waiting->field("reason") ? waiting->field("reason")->str() : "";
        item.base = waiting->field("base") ? waiting->field("base")->str() : "";
        git.waiting_rechain = item;
    }
    return git;
}

std::expected<ovl::sys::UniqueFd, IoError> lock_folder(const Layout &layout, std::string_view id) {
    const std::string dir = join_path(layout.state, "locks");
    auto made = ovl::sys::stdfs::create_dir_all(dir);
    if (!made) {
        return std::unexpected(fail(made.error(), "mkdir locks"));
    }
    return lock_verified(join_path(dir, "folder-" + std::string(id)), LockMode::Exclusive, std::chrono::milliseconds(0),
                         "folder " + std::string(id) + " lock");
}

std::expected<void, IoError> stop_live(RechainWorld &world) {
    if (!world.have_mount) {
        return {};
    }
    auto stopped = stop_folder_mount(world.mount);
    world.have_mount = false;
    return stopped;
}

std::expected<void, IoError> start_live(RechainWorld &world, const std::vector<std::string> &lowers) {
    if (world.mount_request.mountpoint.empty()) {
        return {};
    }
    world.mount_request.lowers = lowers;
    auto started = start_folder_mount(world.fuse_bin, world.mount_request);
    if (!started) {
        return std::unexpected(started.error());
    }
    world.mount = *started;
    world.have_mount = true;
    return {};
}

std::expected<void, IoError> remove_view(const RechainWorld &world, const std::string &name) {
    if (name.empty()) {
        return {};
    }
    auto removed = ovl::sys::stdfs::remove_dir_all(join_path(world.views_root, name));
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(fail(removed.error(), "remove view " + name));
    }
    return {};
}

std::expected<void, IoError> finish_rechain(RechainWorld &world, FolderRecord &record, const FolderRechainJournal &journal,
                                            const json::Value *report) {
    if (record.view != journal.view) {
        record.views += 1;
        record.view = journal.view;
        record.lowers = journal.lowers;
        record.generation = journal.generation;
        if (!record.git) {
            record.git = FolderGit{};
        }
        record.git->base = journal.base;
        record.git->gen_commit = journal.base;
        if (report != nullptr && report->field("head")) {
            record.git->head = report->field("head")->str();
        }
        record.git->conflicts.clear();
        if (report != nullptr && report->field("conflicts") && report->field("conflicts")->is_array()) {
            for (const json::Value &item : report->field("conflicts")->array()) {
                record.git->conflicts.push_back(item.str());
            }
        }
        FolderCleaned cleaned;
        cleaned.base = journal.base;
        if (report != nullptr && report->field("deleted_build_outputs")) {
            cleaned.files = static_cast<int64_t>(report->field("deleted_build_outputs")->array().size());
        }
        if (report != nullptr && report->field("deleted_build_bytes")) {
            cleaned.bytes = report->field("deleted_build_bytes")->integer();
        }
        record.git->cleaned = cleaned;
        record.git->rechains += 1;
        record.pending.reset();
        auto saved = save_folder_record(world.layout, record);
        if (!saved) {
            return saved;
        }
    }
    WS_KILL_POINT("folder-recorded");
    auto dropped = remove_view(world, journal.old_view);
    if (!dropped) {
        return dropped;
    }
    WS_KILL_POINT("folder-old-view-removed");
    auto started = start_live(world, journal.lowers);
    if (!started) {
        return started;
    }
    auto plan_removed = ovl::sys::stdfs::remove_dir_all(plan_dir(record));
    if (!plan_removed && plan_removed.error() != ENOENT) {
        return std::unexpected(fail(plan_removed.error(), "remove plan"));
    }
    return remove_folder_rechain_journal(world.layout, record.id);
}

std::expected<void, IoError> roll_back(RechainWorld &world, FolderRecord &record, const FolderRechainJournal &journal) {
    auto dropped = remove_view(world, journal.view);
    if (!dropped) {
        return dropped;
    }
    record.pending.reset();
    auto saved = save_folder_record(world.layout, record);
    if (!saved) {
        return saved;
    }
    auto started = start_live(world, record.lowers);
    if (!started) {
        return started;
    }
    return remove_folder_rechain_journal(world.layout, record.id);
}

} // namespace

std::expected<void, IoError> mount_view(const std::string &fuse, const std::string &target, const std::string &opts) {
    auto ran = spawn_scrubbed({fuse, "-o", opts, target});
    if (!ran) {
        return std::unexpected(ran.error());
    }
    if (ran->exit_code != 0) {
        std::string detail = ran->err.empty() ? ran->out : ran->err;
        while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r' || detail.back() == ' ')) {
            detail.pop_back();
        }
        return std::unexpected(IoError(EIO, "mount " + target + ": " + detail));
    }
    return {};
}

std::string RechainReport::json() const {
    return json::Value::object({
                                  {"deleted", strings_or_empty(deleted)},
                                  {"deleted_build_bytes", json::Value::integer(deleted_build_bytes)},
                                  {"deleted_build_outputs", strings_or_empty(deleted_build_outputs)},
                                  {"dropped_same_as_new_lower", strings_or_empty(dropped_same_as_new_lower)},
                                  {"skipped_gitlinks", strings_or_empty(skipped_gitlinks)},
                                  {"touched", strings_or_empty(touched)},
                                  {"written", strings_or_empty(written)},
                              })
        .dump();
}

RechainReport rechain_report(std::vector<std::string> written, std::vector<std::string> deleted,
                             std::vector<std::string> skipped, std::vector<std::string> deleted_build,
                             std::vector<std::string> dropped_same, std::vector<std::string> touched, uint64_t bytes) {
    RechainReport report;
    report.written = std::move(written);
    report.deleted = std::move(deleted);
    report.skipped_gitlinks = std::move(skipped);
    report.deleted_build_outputs = std::move(deleted_build);
    report.deleted_build_bytes = static_cast<int64_t>(bytes);
    report.dropped_same_as_new_lower = std::move(dropped_same);
    report.touched = std::move(touched);
    return report;
}

bool glob_case(std::string_view pattern, std::string_view name) {
    std::size_t pi = 0;
    std::size_t ni = 0;
    int star_p = -1;
    int star_n = -1;
    while (ni < name.size()) {
        if (pi < pattern.size() && pattern[pi] == '*') {
            star_p = static_cast<int>(pi);
            star_n = static_cast<int>(ni);
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '?') {
            ++pi;
            ++ni;
        } else if (pi < pattern.size() && pattern[pi] == '[') {
            std::string cls;
            std::size_t next = pi + 1;
            bool negate = false;
            if (next < pattern.size() && pattern[next] == '!') {
                negate = true;
                ++next;
            }
            if (next < pattern.size() && pattern[next] == ']') {
                cls.push_back(']');
                ++next;
            }
            while (next < pattern.size() && pattern[next] != ']') {
                cls.push_back(pattern[next]);
                ++next;
            }
            if (next >= pattern.size()) {
                if (name[ni] != '[') {
                    return false;
                }
                ++pi;
                ++ni;
                continue;
            }
            bool hit = false;
            for (std::size_t i = 0; i < cls.size(); ++i) {
                if (i + 2 < cls.size() && cls[i + 1] == '-') {
                    if (cls[i] <= name[ni] && name[ni] <= cls[i + 2]) {
                        hit = true;
                    }
                    i += 2;
                    continue;
                }
                if (cls[i] == name[ni]) {
                    hit = true;
                }
            }
            if (hit == negate) {
                return false;
            }
            pi = next + 1;
            ++ni;
        } else if (pi < pattern.size() && pattern[pi] == name[ni]) {
            ++pi;
            ++ni;
        } else if (star_p >= 0) {
            ++star_n;
            pi = static_cast<std::size_t>(star_p) + 1;
            ni = static_cast<std::size_t>(star_n);
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*') {
        ++pi;
    }
    return pi == pattern.size();
}

std::vector<std::string> build_outputs(const std::vector<std::string> &ignored, const std::vector<std::string> &dirs,
                                       const std::vector<std::string> &work) {
    std::vector<std::string> out;
    for (const std::string &path : ignored) {
        if (!under_build_dir(path, dirs)) {
            continue;
        }
        bool keep = false;
        for (const std::string &glob : work) {
            keep = keep || glob_case(glob, path);
        }
        if (!keep) {
            out.push_back(path);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::expected<std::vector<std::string>, IoError> upper_files(const std::string &upper) {
    std::vector<std::string> out;
    std::vector<std::string> stack{upper};
    while (!stack.empty()) {
        const std::string dir = stack.back();
        stack.pop_back();
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) {
            return std::unexpected(fail(entries.error(), "read " + dir));
        }
        for (const auto &entry : *entries) {
            if (!entry.ok()) {
                return std::unexpected(fail(entry.metadata.error(), "lstat " + entry.path));
            }
            std::string rel = entry.path.size() > upper.size() ? entry.path.substr(upper.size() + 1) : entry.name;
            if (S_ISDIR(entry.metadata->st_mode) && entry.name == ".git") {
                continue;
            }
            if (S_ISDIR(entry.metadata->st_mode)) {
                stack.push_back(entry.path);
                continue;
            }
            if (entry.name == ".git" || entry.name.rfind(".wh.", 0) == 0) {
                continue;
            }
            if (S_ISCHR(entry.metadata->st_mode) && entry.metadata->st_rdev == 0) {
                continue;
            }
            out.push_back(rel);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::expected<std::vector<std::string>, IoError> touch_upper_files(const std::string &upper,
                                                                  const std::set<std::string> &skip) {
    auto files = upper_files(upper);
    if (!files) {
        return std::unexpected(files.error());
    }
    std::vector<std::string> touched;
    const auto now = ws::sysx::realtime_clock();
    timespec ts[2] = {};
    ts[0].tv_sec = now.sec;
    ts[0].tv_nsec = now.nsec;
    ts[1] = ts[0];
    for (const std::string &path : *files) {
        if (skip.count(path) != 0) {
            continue;
        }
        auto parts = split_rel(path);
        if (!parts || parts->empty()) {
            return std::unexpected(fail(EINVAL, "touch " + path));
        }
        std::string parent = upper;
        for (std::size_t i = 0; i + 1 < parts->size(); ++i) {
            parent = join_path(parent, (*parts)[i]);
        }
        const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            return std::unexpected(fail(errno, "open " + parent));
        }
        if (::utimensat(fd, parts->back().c_str(), ts, AT_SYMLINK_NOFOLLOW) != 0) {
            const int err = errno;
            ::close(fd);
            return std::unexpected(fail(err, "utimensat " + path));
        }
        ::close(fd);
        touched.push_back(path);
    }
    return touched;
}

std::expected<void, IoError> unmount_quiet(const std::string &path) {
    const char *helper = "/usr/bin/fusermount3";
    if (::access(helper, X_OK) != 0) {
        helper = "/usr/bin/fusermount";
    }
    auto ran = spawn_scrubbed({helper, "-u", "-z", path});
    if (!ran) {
        return {};
    }
    return {};
}

std::string folder_record_path(const Layout &layout, std::string_view id) {
    return join_path(join_path(layout.state, "folders"), std::string(id) + ".json");
}

std::expected<void, IoError> save_folder_record(const Layout &layout, const FolderRecord &record) {
    std::vector<std::pair<std::string, json::Value>> fields = {
        {"id", json::Value::string(record.id)},
        {"project", json::Value::string(record.project)},
        {"owner_uid", json::Value::integer(record.owner_uid)},
        {"owner_gid", json::Value::integer(record.owner_gid)},
        {"kind", json::Value::string(record.kind)},
        {"generation", json::Value::string(record.generation)},
        {"lowers", json::Value::strings(record.lowers)},
        {"view", json::Value::string(record.view)},
        {"views", json::Value::integer(record.views)},
        {"mount", json::Value::string(record.mount)},
        {"store", json::Value::string(record.store)},
        {"build_dirs", json::Value::strings(record.build_dirs)},
        {"ignored_work", json::Value::strings(record.ignored_work)},
    };
    if (record.git) {
        fields.emplace_back("git", git_json(*record.git));
    }
    return atomic_write(folder_record_path(layout, record.id), json::Value::object(fields).dump() + "\n");
}

std::expected<FolderRecord, IoError> load_folder_record(const Layout &layout, std::string_view id) {
    auto text = read_bytes(folder_record_path(layout, id));
    if (!text) {
        return std::unexpected(text.error());
    }
    auto parsed = json::parse(*text);
    if (!parsed) {
        return std::unexpected(fail(EINVAL, parsed.error()));
    }
    FolderRecord record;
    auto str = [&](const char *key) {
        const json::Value *field = parsed->field(key);
        return field && field->kind() == json::Value::Kind::String ? field->str() : std::string();
    };
    record.id = str("id");
    record.project = str("project");
    record.owner_uid = parsed->field("owner_uid") ? parsed->field("owner_uid")->integer() : 0;
    record.owner_gid = parsed->field("owner_gid") ? parsed->field("owner_gid")->integer() : 0;
    record.kind = str("kind");
    record.generation = str("generation");
    if (const json::Value *lowers = parsed->field("lowers")) {
        for (const json::Value &item : lowers->array()) {
            record.lowers.push_back(item.str());
        }
    }
    record.view = str("view");
    record.views = parsed->field("views") ? parsed->field("views")->integer() : 0;
    record.mount = str("mount");
    record.store = str("store");
    if (const json::Value *dirs = parsed->field("build_dirs")) {
        for (const json::Value &item : dirs->array()) {
            record.build_dirs.push_back(item.str());
        }
    }
    if (const json::Value *work = parsed->field("ignored_work")) {
        for (const json::Value &item : work->array()) {
            record.ignored_work.push_back(item.str());
        }
    }
    if (const json::Value *git = parsed->field("git")) {
        record.git = git_from(*git);
    }
    return record;
}

std::expected<RechainRun, IoError> run_rechain(const FolderRecord &record, const std::string &fuse, std::string_view mode,
                                               const std::string &store, const std::vector<std::string> &old_lowers,
                                               const std::vector<std::string> &next_lowers, const std::string &base) {
    if (!record.git) {
        return std::unexpected(fail(EINVAL, "folder " + record.id + ": no git part"));
    }
    (void)unmount_quiet(join_path(scratch_of(record), "view"));
    (void)unmount_quiet(join_path(scratch_of(record), "mnt"));
    auto removed = ovl::sys::stdfs::remove_dir_all(scratch_of(record));
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(fail(removed.error(), "remove scratch"));
    }
    auto scratch = ovl::sys::stdfs::create_dir_all(scratch_of(record));
    if (!scratch) {
        return std::unexpected(fail(scratch.error(), "mkdir scratch"));
    }
    auto work = ovl::sys::stdfs::create_dir_all(work_of(record));
    if (!work) {
        return std::unexpected(fail(work.error(), "mkdir work"));
    }
    auto view = build_git_view(record);
    if (!view) {
        return std::unexpected(view.error());
    }
    Runner runner{record, fuse, std::string(mode), store, old_lowers, next_lowers, base};
    const bool resumed = file_exists(join_path(runner.plan(), "plan.json"));
    Plan plan;
    if (resumed) {
        auto loaded = load_plan(join_path(runner.plan(), "plan.json"));
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
        plan = std::move(*loaded);
    } else {
        auto made = make_plan(runner);
        if (!made) {
            if (made.error().text.rfind("waiting:", 0) == 0) {
                const std::string reason = made.error().text.substr(std::string("waiting:").size() + 1);
                RechainRun run;
                run.waiting = true;
                run.json = json::Value::object({{"mode", json::Value::string(std::string(mode))},
                                                {"waiting", json::Value::string(reason)}})
                               .dump() +
                           "\n";
                return run;
            }
            return std::unexpected(made.error());
        }
        plan = std::move(*made);
    }
    WS_KILL_POINT("folder-planned");
    auto applied = rechain_apply(runner, plan);
    if (!applied) {
        return std::unexpected(applied.error());
    }
    std::vector<std::pair<std::string, json::Value>> doc = {
        {"base", json::Value::string(plan.base)},
        {"conflicts", json::Value::strings(plan.conflicts)},
        {"deleted", json::Value::strings(applied->deleted)},
        {"deleted_build_bytes", json::Value::integer(applied->deleted_build_bytes)},
        {"deleted_build_outputs", json::Value::strings(applied->deleted_build_outputs)},
        {"dropped_same_as_new_lower", json::Value::strings(applied->dropped_same_as_new_lower)},
        {"head", json::Value::string(plan.head)},
        {"mode", json::Value::string(std::string(mode))},
        {"resumed", json::Value::boolean(resumed)},
        {"skipped_gitlinks", json::Value::strings(applied->skipped_gitlinks)},
        {"touched", json::Value::strings(applied->touched)},
        {"written", json::Value::strings(applied->written)},
    };
    auto kept = copy_objects(join_path(runner.plan(), "objects"), join_path(shadow_repo_of(record), "objects"));
    if (!kept) {
        return std::unexpected(kept.error());
    }
    auto synced = sync_back(record);
    if (!synced) {
        return std::unexpected(synced.error());
    }
    RechainRun run;
    run.json = json::Value::object(std::move(doc)).dump() + "\n";
    return run;
}

std::expected<std::string, IoError> folder_rechain(RechainWorld &world, FolderRecord record, const std::string &base,
                                                   const std::string &generation,
                                                   const std::vector<std::string> &new_lowers) {
    auto lock = lock_folder(world.layout, record.id);
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (!record.git) {
        return std::unexpected(fail(EINVAL, "folder " + record.id + ": no git part"));
    }
    if (base == record.git->base) {
        return std::string();
    }
    FolderRechainJournal journal;
    journal.base = base;
    journal.old_base = record.git->base;
    journal.generation = generation;
    journal.view = "folder-" + record.id + "-" + std::to_string(record.views + 1);
    journal.old_view = record.view;
    journal.started = rfc3339_utc();
    auto wrote = write_folder_rechain_journal(world.layout, record.id, journal);
    if (!wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-journaled");
    auto view_dir = ovl::sys::stdfs::create_dir_all(join_path(world.views_root, journal.view));
    if (!view_dir) {
        return std::unexpected(fail(view_dir.error(), "mkdir view"));
    }
    journal.lowers = new_lowers;
    wrote = write_folder_rechain_journal(world.layout, record.id, journal);
    if (!wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-view");
    auto stopped = stop_live(world);
    if (!stopped) {
        return std::unexpected(stopped.error());
    }
    WS_KILL_POINT("folder-stopped");
    auto ran = run_rechain(record, world.fuse_bin, "rechain", world.object_store, record.lowers, new_lowers, base);
    if (!ran) {
        if (file_exists(join_path(plan_dir(record), "plan.json"))) {
            return std::unexpected(ran.error());
        }
        auto back = roll_back(world, record, journal);
        if (!back) {
            return std::unexpected(back.error());
        }
        return std::unexpected(ran.error());
    }
    if (ran->waiting) {
        auto back = roll_back(world, record, journal);
        if (!back) {
            return std::unexpected(back.error());
        }
        auto parsed = json::parse(ran->json);
        FolderWaiting waiting;
        waiting.at = rfc3339_utc();
        waiting.reason = parsed && parsed->field("waiting") ? parsed->field("waiting")->str() : "";
        waiting.base = base;
        record.git->waiting_rechain = waiting;
        auto saved = save_folder_record(world.layout, record);
        if (!saved) {
            return std::unexpected(saved.error());
        }
        return ran->json;
    }
    auto parsed = json::parse(ran->json);
    if (!parsed) {
        return std::unexpected(fail(EINVAL, parsed.error()));
    }
    record.git->waiting_rechain.reset();
    auto finished = finish_rechain(world, record, journal, &*parsed);
    if (!finished) {
        return std::unexpected(finished.error());
    }
    return ran->json;
}

std::expected<void, IoError> recover_rechain(RechainWorld &world, std::string_view id) {
    auto lock = lock_folder(world.layout, id);
    if (!lock) {
        if (lock.error().text.find("not acquired") != std::string::npos) {
            return {};
        }
        return std::unexpected(lock.error());
    }
    auto journal = read_folder_rechain_journal(world.layout, id);
    if (!journal) {
        if (journal.error().errno_value == ENOENT) {
            return {};
        }
        return std::unexpected(journal.error());
    }
    auto record = load_folder_record(world.layout, id);
    if (!record) {
        return std::unexpected(record.error());
    }
    if (record->view == journal->view) {
        return finish_rechain(world, *record, *journal, nullptr);
    }
    if (!journal->lowers.empty() && file_exists(join_path(plan_dir(*record), "plan.json"))) {
        auto stopped = stop_live(world);
        if (!stopped) {
            return stopped;
        }
        auto ran = run_rechain(*record, world.fuse_bin, "rechain", world.object_store, record->lowers, journal->lowers,
                               journal->base);
        if (!ran || ran->waiting) {
            return std::unexpected(ran ? fail(EAGAIN, "rechain still waiting") : ran.error());
        }
        auto parsed = json::parse(ran->json);
        if (!parsed) {
            return std::unexpected(fail(EINVAL, parsed.error()));
        }
        return finish_rechain(world, *record, *journal, &*parsed);
    }
    return roll_back(world, *record, *journal);
}

} // namespace ws
