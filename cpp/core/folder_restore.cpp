// SPDX-License-Identifier: GPL-2.0-or-later
//
// planRestore, applyRestore and runRestoreGoWith (folder_restore.hpp states
// which Go lines each one is). The git runs are folder_repo.hpp's
// service_git_output with restore_alternates: the exact command line and
// environment Go's restoreRunner.git builds. The entry writes and the mtime
// pass are folder_rechain.hpp's plan_entries and touch_upper_files, the two
// halves Go's rechain apply and applyRestore share.

#include "core/folder_restore.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <set>

#include "core/folder_overlay.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_shadow.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/path_util.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// A failed git run or a parse: the errno a caller that logs the failure names
// when the failure is neither a refusal nor an exit status.
constexpr int kGoFailure = EIO;

RestoreFailure failure(int errno_value, std::string text) { return RestoreFailure{errno_value, std::move(text), {}, {}}; }

RestoreFailure from_io(const IoError &error) { return RestoreFailure{error.errno_value, error.to_string(), {}, {}}; }

// refusedError: Go's error chain asks for a *refusedPathError; overlay_put's
// refusal is the only one a restore's apply meets. Its sentence is the
// restore's own: refusedError restates the ruling as a write. A refusal's text
// is "refused <path>: <why>; a service-side operation never follows a link the
// client placed (ruling F1)"; the path and why are copied out of it.
RestoreFailure from_put(const IoError &error) {
    RestoreFailure out = from_io(error);
    const std::string head = "refused ";
    if (error.text.rfind(head, 0) != 0) {
        return out;
    }
    const std::size_t sep = error.text.find(": ", head.size());
    const std::size_t why_end = error.text.find("; a service-side operation", sep);
    if (sep == std::string::npos || why_end == std::string::npos) {
        return out;
    }
    const std::string path = error.text.substr(head.size(), sep - head.size());
    const std::string why = error.text.substr(sep + 2, why_end - sep - 2);
    out.write_refusal =
        "refused " + path + ": " + why + "; a service-side write never follows a link the client placed (ruling F1)";
    return out;
}

std::string git_view_of(const FolderRecord &folder) { return git_view_path(folder); }

// gitLine: strings.TrimSpace of a git run's stdout.
std::string git_line(std::string out) { return trim_space(out); }

std::expected<std::string, RestoreFailure> git(const FolderRecord &folder, const std::string &obj,
                                               const std::vector<std::string> &args) {
    auto ran = obj.empty() ? service_git_output_at(folder, git_view_of(folder), restore_alternates(folder), args)
                           : service_git_output_at_objects(folder, git_view_of(folder), restore_alternates(folder), obj, args);
    if (!ran) {
        return std::unexpected(failure(kGoFailure, ran.error().to_string()));
    }
    return git_line(*ran);
}

// Two sorted, de-duplicated lists unioned and sorted again (Go's
// append(a, b...), slices.Sort, slices.Compact).
std::vector<std::string> sorted_union(std::vector<std::string> left, const std::vector<std::string> &right) {
    left.insert(left.end(), right.begin(), right.end());
    std::sort(left.begin(), left.end());
    left.erase(std::unique(left.begin(), left.end()), left.end());
    return left;
}

// mx: git merge-tree --write-tree (the tree, the conflicted paths). Go reads
// its first line as the tree and every non-empty line after it until the
// first empty one as a conflict.
std::expected<std::pair<std::string, std::vector<std::string>>, RestoreFailure>
merge(const FolderRecord &folder, const std::string &obj, const std::string &base, const std::string &ours,
      const std::string &theirs) {
    // merge-tree --write-tree writes the merged tree, so it runs where every
    // plan run does: with the plan's objects as the object directory.
    auto ran = obj.empty() ? service_git_output_status(
                                 folder, git_view_of(folder), restore_alternates(folder),
                                 {"merge-tree", "--write-tree", "--name-only", "--merge-base=" + base, ours, theirs})
                           : service_git_output_status_at_objects(
                                 folder, git_view_of(folder), restore_alternates(folder), obj,
                                 {"merge-tree", "--write-tree", "--name-only", "--merge-base=" + base, ours, theirs});
    if (!ran) {
        return std::unexpected(failure(kGoFailure, ran.error().to_string()));
    }
    // merge-tree exits 1 when the merge conflicts; its stdout is still the
    // tree and the paths.
    if (ran->code != 0 && ran->code != 1) {
        return std::unexpected(failure(kGoFailure, trim_space(ran->err)));
    }
    const auto nl = ran->out.find('\n');
    const std::string first = git_line(ran->out.substr(0, nl));
    if (first.empty()) {
        return std::unexpected(failure(kGoFailure, "merge-tree " + base + " " + ours + " " + theirs +
                                                       " printed no tree: " + trim_space(ran->err)));
    }
    std::vector<std::string> conflicts;
    std::size_t at = nl == std::string::npos ? ran->out.size() : nl + 1;
    while (at < ran->out.size()) {
        const auto end = ran->out.find('\n', at);
        std::string line = ran->out.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (line.empty() || line == "\r") {
            break;
        }
        if (line.back() == '\r') {
            line.pop_back();
        }
        conflicts.push_back(std::move(line));
        if (end == std::string::npos) {
            break;
        }
        at = end + 1;
    }
    std::sort(conflicts.begin(), conflicts.end());
    conflicts.erase(std::unique(conflicts.begin(), conflicts.end()), conflicts.end());
    return std::pair<std::string, std::vector<std::string>>{first, std::move(conflicts)};
}

// parseDiff (folder_rechain_go.go:176's rechainEntry list): a -z diff-tree's
// ":<mode> <mode> <blob> <blob> <status>\0<path>\0".
std::expected<std::vector<RestorePlanEntry>, RestoreFailure> parse_diff(const std::string &raw) {
    std::vector<RestorePlanEntry> out;
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t nul = raw.find('\0', i);
        const std::string meta = raw.substr(i, nul == std::string::npos ? std::string::npos : nul - i);
        if (nul == std::string::npos) {
            break;
        }
        const std::size_t path_end = raw.find('\0', nul + 1);
        const std::string path = raw.substr(nul + 1, path_end == std::string::npos ? std::string::npos : path_end - nul - 1);
        i = path_end == std::string::npos ? raw.size() : path_end + 1;
        if (meta.empty()) {
            continue;
        }
        std::vector<std::string> fields;
        std::size_t start = meta[0] == ':' ? 1 : 0;
        while (start <= meta.size()) {
            const std::size_t sp = meta.find(' ', start);
            const std::size_t stop = sp == std::string::npos ? meta.size() : sp;
            if (stop > start) {
                fields.push_back(meta.substr(start, stop - start));
            }
            if (sp == std::string::npos) {
                break;
            }
            start = sp + 1;
        }
        if (fields.size() != 5) {
            return std::unexpected(failure(kGoFailure, "diff-tree record " + meta));
        }
        out.push_back(RestorePlanEntry{path, fields[0], fields[1], fields[3], fields[4]});
    }
    return out;
}

bool has_mode(const std::string &mode, const char *needle) { return mode.find(needle) != std::string::npos; }

std::expected<void, IoError> remove_any(const std::string &path) {
    auto removed = ovl::sys::stdfs::remove_dir_all(path);
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(IoError(removed.error(), "remove " + path));
    }
    return {};
}

bool path_exists(const std::string &path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

// emptyDir (folder.go:1891): every entry below DIR removed, the directory
// kept. An unreadable DIR is Go's os.ReadDir error.
std::expected<void, IoError> empty_dir(const std::string &dir) {
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return std::unexpected(IoError(entries.error(), "read " + dir));
    }
    for (const auto &entry : *entries) {
        auto removed = ovl::sys::stdfs::remove_dir_all(entry.path);
        if (!removed) {
            return std::unexpected(IoError(removed.error(), "remove " + entry.path));
        }
    }
    return {};
}

} // namespace

std::vector<std::string> restore_alternates(const FolderRecord &folder) {
    // The plan's object directory is not an alternate: it is the run's
    // GIT_OBJECT_DIRECTORY (git, below), where git writes the plan's commits
    // and trees and therefore also reads them. As a read-only alternate it
    // made the plan store empty, and nothing outside ever had those objects.
    // The folder's own repository stays: it resolves a resumed plan's writes
    // before the first run synced them away into the view and itself.
    std::vector<std::string> alternates = {join_path(git_view_of(folder), "objects"),
                                           join_path(shadow_repo(folder), "objects"),
                                           join_path(folder.git->repo, "objects")};
    const auto more = folder_alternates(folder);
    alternates.insert(alternates.end(), more.begin(), more.end());
    return alternates;
}

std::expected<std::string, IoError> build_restore_git_view(const FolderRecord &folder) {
    return build_folder_git_view(folder);
}

std::expected<RestorePlan, RestoreFailure> plan_restore(const FolderRecord &folder, std::string_view old_base,
                                                        const ShadowSnapshot &shadow) {
    const std::string plan_dir = join_path(folder.store, "rechain-plan");
    // x.planDir is <store>/rechain-plan; Go's restoreRunner is built with it.
    const std::string tmp = plan_dir + ".tmp";
    if (auto removed = remove_any(tmp); !removed) {
        return std::unexpected(from_io(removed.error()));
    }
    if (auto made = mkdir_all_0700(join_path(tmp, "objects/info")); !made) {
        return std::unexpected(from_io(made.error()));
    }
    const std::string obj = join_path(tmp, "objects");
    std::string from;
    if (old_base.empty()) {
        from = shadow.base;
    } else {
        from = std::string(old_base);
    }
    const std::string head = shadow.head;
    const std::string i_tree = shadow.index_tree;
    const std::string w_tree = shadow.w_tree;
    const std::string base = folder.pending ? folder.pending->base : std::string();
    // rev-parse reads a name that starts with a dash as an option (Go's own
    // call never carries one: a record's head is a commit id), so a head read
    // as "" is refused here rather than passed on.
    if (head.empty()) {
        return std::unexpected(failure(kGoFailure, "the shadow record names no head"));
    }
    auto head_tree = git(folder, obj, {"rev-parse", head + "^{tree}"});
    if (!head_tree) {
        return std::unexpected(head_tree.error());
    }
    RestorePlan plan;
    plan.mode = "restore";
    plan.head_before = head;
    plan.base = base;
    plan.shadow = shadow.commit;
    plan.shadow_taken = shadow.taken;
    plan.modes = shadow.modes;
    plan.i_tree = i_tree;
    plan.w_tree = w_tree;
    plan.head_conflicts = std::vector<std::string>{};
    plan.conflicts = std::vector<std::string>{};
    plan.gitlinks = std::vector<std::string>{};
    auto repo_of = [&](const std::string &tree, const char *what) {
        return git(folder, obj, {"commit-tree", tree, "-p", head, "-m", std::string("folder rechain: ") + what});
    };
    if (auto index = repo_of(i_tree, "index"); index) {
        plan.I = std::move(*index);
    } else {
        return std::unexpected(index.error());
    }
    if (auto work = repo_of(w_tree, "working tree"); work) {
        plan.W = std::move(*work);
    } else {
        return std::unexpected(work.error());
    }
    auto m_tree = merge(folder, obj, from, head, base);
    if (!m_tree) {
        return std::unexpected(m_tree.error());
    }
    auto committed = git(folder, obj, {"commit-tree", m_tree->first, "-p", head, "-p", base, "-m",
                                       "folder rechain onto " + base});
    if (!committed) {
        return std::unexpected(committed.error());
    }
    auto t_merge = merge(folder, obj, *head_tree, *committed, w_tree);
    if (!t_merge) {
        return std::unexpected(t_merge.error());
    }
    auto i_merge = merge(folder, obj, *head_tree, *committed, i_tree);
    if (!i_merge) {
        return std::unexpected(i_merge.error());
    }
    plan.head = *committed;
    plan.m_tree = m_tree->first;
    plan.t_tree = t_merge->first;
    plan.index_tree = i_merge->first;
    // Both, as folder_rechain.py:503: head_conflicts is the conflicts of
    // merging HEAD with the new base and conflicts is the union with T's.
    plan.head_conflicts = m_tree->second;
    plan.conflicts = sorted_union(t_merge->second, m_tree->second);
    // What the empty upper must receive: the new base's tree under T.
    if (base.empty()) {
        return std::unexpected(failure(kGoFailure, "the folder has no pending base"));
    }
    auto base_tree = git(folder, obj, {"rev-parse", base + "^{tree}"});
    if (!base_tree) {
        return std::unexpected(base_tree.error());
    }
    auto diff = git(folder, obj, {"diff-tree", "-r", "-z", "--no-renames", *base_tree, plan.t_tree});
    if (!diff) {
        return std::unexpected(diff.error());
    }
    // parseDiff reads the raw -z bytes: the trim git_line applies would eat a
    // record's trailing NUL-free text, but not a mode or a blob name. The
    // diff's paths cannot hold a newline before its NUL, so TrimSpace is the
    // empty-output check alone.
    // The plan's objects are the run's GIT_OBJECT_DIRECTORY, the same as
    // every other plan run (merge-tree wrote t_tree there): as a read-only
    // alternate this call could not see it.
    auto ran_diff = service_git_output_at_objects(
        folder, git_view_of(folder), restore_alternates(folder), obj,
        service_git_argv(folder, {"diff-tree", "-r", "-z", "--no-renames", *base_tree, plan.t_tree}));
    if (!ran_diff) {
        return std::unexpected(failure(kGoFailure, ran_diff.error().to_string()));
    }
    auto entries = parse_diff(*ran_diff);
    if (!entries) {
        return std::unexpected(entries.error());
    }
    plan.entries = std::move(*entries);
    // gitlinks: every 160000 entry of T (folder_rechain.py:518 lists T with
    // ls-tree, not the diff), so a submodule the plan does not touch is
    // reported.
    auto tree = git(folder, obj, {"ls-tree", "-r", "-z", plan.t_tree});
    if (!tree) {
        return std::unexpected(tree.error());
    }
    {
        const std::string &raw = *tree;
        for (std::size_t at = 0; at < raw.size();) {
            const std::size_t nul = raw.find('\0', at);
            const std::string line = raw.substr(at, nul == std::string::npos ? std::string::npos : nul - at);
            const auto tab = line.find('\t');
            if (tab != std::string::npos && line.rfind("160000 ", 0) == 0) {
                plan.gitlinks->push_back(line.substr(tab + 1));
            }
            if (nul == std::string::npos) {
                break;
            }
            at = nul + 1;
        }
    }
    std::vector<OverlayPutEntry> puts;
    for (const RestorePlanEntry &entry : *plan.entries) {
        if (!has_mode(entry.old_mode, "160000") && !has_mode(entry.mode, "160000")) {
            puts.push_back(OverlayPutEntry{entry.path, has_mode(entry.old_mode, "120000") || has_mode(entry.mode, "120000")});
        }
    }
    // Ruling F1: a client symlink step 5 would pass is refused here, before
    // the plan exists, so the restore rolls back and the folder stays as it was.
    if (auto checked = check_puts(folder_upper(folder), puts); !checked) {
        return std::unexpected(from_put(checked.error()));
    }
    // os.WriteFile(tmp/plan.json, b, 0600): write it, one file, no temporary
    // and no fsync (the rename below is what makes it whole).
    {
        const std::string path = join_path(tmp, "plan.json");
        const std::string bytes = marshal_restore_plan(plan);
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) {
            return std::unexpected(failure(errno, "open " + path));
        }
        const auto wrote = ovl::sys::stdfs::write_all(fd, bytes);
        const int err = wrote ? 0 : wrote.error();
        ::close(fd);
        if (err != 0) {
            return std::unexpected(failure(err, "write " + path));
        }
    }
    if (::rename(tmp.c_str(), plan_dir.c_str()) != 0) {
        return std::unexpected(failure(errno, "rename " + tmp));
    }
    return plan;
}

std::expected<RestoreReport, RestoreFailure> apply_restore(const FolderRecord &folder, const RestorePlan &plan,
                                                           std::string_view base) {
    const std::string upper = folder_upper(folder);
    if (auto emptied = empty_dir(join_path(folder.store, "work")); !emptied) {
        return std::unexpected(from_io(emptied.error()));
    }
    const std::string obj = join_path(join_path(folder.store, "rechain-plan"), "objects");
    // The entry loop is Go's apply loop, not rechain_apply's: applyRestore
    // pushes a deleted path after the put whatever its result (Go appends
    // before it checks err), and its entries are the plan's own.
    RestoreReport report;
    report.written.reserve(plan.entries ? plan.entries->size() : 0);
    for (std::size_t n = 0; n < (plan.entries ? plan.entries->size() : 0); ++n) {
        const RestorePlanEntry &entry = (*plan.entries)[n];
        if (has_mode(entry.old_mode, "160000") || has_mode(entry.mode, "160000")) {
            report.skipped_gitlinks.push_back(entry.path); // a submodule's checkout comes from the lower
            continue;
        }
        const bool was_link = has_mode(entry.old_mode, "120000") || has_mode(entry.mode, "120000");
        std::expected<void, IoError> put = {};
        if (entry.status == "D") {
            put = overlay_put(upper, folder.lowers, entry.path, "absent", {}, 0, was_link);
            report.deleted.push_back(entry.path);
        } else {
            // The plan's objects as the run's object directory, as every plan
            // and apply run has them (gitEnv): the blob is read where it was
            // written.
            auto blob = service_git_output_at_objects(folder, git_view_of(folder), restore_alternates(folder), obj,
                                                      service_git_argv(folder, {"cat-file", "blob", entry.blob}));
            if (!blob) {
                return std::unexpected(failure(kGoFailure, blob.error().to_string()));
            }
            const std::string kind = entry.mode == "120000" ? "symlink" : "file";
            const uint32_t mode = entry.mode == "100755" ? 0755 : 0644;
            put = overlay_put(upper, folder.lowers, entry.path, kind, *blob, mode, was_link);
            report.written.push_back(entry.path);
        }
        if (!put) {
            return std::unexpected(from_put(put.error()));
        }
        if (n == (plan.entries ? plan.entries->size() : 0) / 2) {
            WS_KILL_POINT("folder-applying");
        }
    }
    // The exact permission bits the shadow recorded (a tree keeps only 644/755).
    {
        std::vector<std::pair<std::string, std::string>> modes;
        if (plan.modes) {
            modes = *plan.modes;
        }
        std::sort(modes.begin(), modes.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &kv : modes) {
            // strconv.ParseUint(s, 8, 32): the whole text, base 8, 32 bits.
            const std::string &text = kv.second;
            unsigned long long value = 0;
            bool ok = !text.empty() && text.size() <= 11;
            for (char c : text) {
                if (c < '0' || c > '7') {
                    ok = false;
                    break;
                }
                value = value * 8 + static_cast<unsigned long long>(c - '0');
            }
            if (value > 0xFFFFFFFFull) {
                ok = false;
            }
            if (!ok) {
                return std::unexpected(failure(kGoFailure, "the plan's mode " + json::Value::string(text).dump() + " of " + kv.first));
            }
            auto shown = chmod_shown(upper, folder.lowers, kv.first, static_cast<uint32_t>(value));
            if (!shown) {
                return std::unexpected(from_put(shown.error()));
            }
        }
    }
    // The new commits and blobs into the folder's repository (the agent's git
    // needs them); restore reads no ignored files, so no mount is needed.
    if (auto copied = copy_objects_to(obj, join_path(git_view_of(folder), "objects")); !copied) {
        return std::unexpected(from_io(copied.error()));
    }
    if (auto updated = git(folder, "", {"update-ref", "--no-deref", "-m", "folder restore onto " + std::string(base), "HEAD", plan.head});
        !updated) {
        return std::unexpected(updated.error());
    }
    if (auto read_tree = git(folder, "", {"read-tree", plan.index_tree}); !read_tree) {
        return std::unexpected(read_tree.error());
    }
    WS_KILL_POINT("folder-written");
    auto touched = touch_upper_files(upper, std::set<std::string>{});
    if (!touched) {
        return std::unexpected(from_io(touched.error()));
    }
    report.touched = std::move(*touched);
    WS_KILL_POINT("folder-applied");
    report.head_before = plan.head_before;
    report.base = plan.base;
    report.shadow = plan.shadow;
    report.shadow_taken = plan.shadow_taken;
    report.I = plan.I;
    report.i_tree = plan.i_tree;
    report.W = plan.W;
    report.w_tree = plan.w_tree;
    report.m_tree = plan.m_tree;
    report.head = plan.head;
    report.t_tree = plan.t_tree;
    report.index_tree = plan.index_tree;
    report.modes = plan.modes ? *plan.modes : std::vector<std::pair<std::string, std::string>>{};
    report.head_conflicts = plan.head_conflicts ? *plan.head_conflicts : std::vector<std::string>{};
    report.conflicts = plan.conflicts ? *plan.conflicts : std::vector<std::string>{};
    report.gitlinks = plan.gitlinks ? *plan.gitlinks : std::vector<std::string>{};
    return report;
}

std::string restore_job_line(const RestoreReport &report, bool resumed) {
    // json.NewEncoder(out).Encode(rep) of applyRestore's map[string]any with
    // "resumed" added: encoding/json sorts a map's keys, an empty list is []
    // and never null.
    std::vector<std::pair<std::string, json::Value>> modes;
    for (const auto &kv : report.modes) {
        modes.emplace_back(kv.first, json::Value::string(kv.second));
    }
    return json::Value::object({
                                   {"base", json::Value::string(report.base)},
                                   {"conflicts", json::Value::strings(report.conflicts)},
                                   {"deleted", json::Value::strings(report.deleted)},
                                   {"deleted_build_bytes", json::Value::integer(0)},
                                   {"deleted_build_outputs", json::Value::strings({})},
                                   {"dropped_same_as_new_lower", json::Value::strings({})},
                                   {"gitlinks", json::Value::strings(report.gitlinks)},
                                   {"head", json::Value::string(report.head)},
                                   {"head_before", json::Value::string(report.head_before)},
                                   {"head_conflicts", json::Value::strings(report.head_conflicts)},
                                   {"I", json::Value::string(report.I)},
                                   {"I_tree", json::Value::string(report.i_tree)},
                                   {"index_tree", json::Value::string(report.index_tree)},
                                   {"M_tree", json::Value::string(report.m_tree)},
                                   {"mode", json::Value::string("restore")},
                                   {"modes", json::Value::object(std::move(modes))},
                                   {"resumed", json::Value::boolean(resumed)},
                                   {"shadow", json::Value::string(report.shadow)},
                                   {"shadow_taken", json::Value::string(report.shadow_taken)},
                                   {"skipped_gitlinks", json::Value::strings(report.skipped_gitlinks)},
                                   {"T_tree", json::Value::string(report.t_tree)},
                                   {"touched", json::Value::strings(report.touched)},
                                   {"W", json::Value::string(report.W)},
                                   {"W_tree", json::Value::string(report.w_tree)},
                                   {"written", json::Value::strings(report.written)},
                               })
               .dump() +
           "\n";
}

std::expected<std::string, RestoreFailure> run_restore(const FolderRecord &folder, std::string_view old_base) {
    const std::string plan_dir = join_path(folder.store, "rechain-plan");
    // unmountQuietly of the private views, then the scratch removed and
    // created 0700 (Go's os.MkdirAll(scratch, 0700)).
    (void)unmount_quiet(join_path(join_path(folder.store, "scratch"), "view"));
    (void)unmount_quiet(join_path(join_path(folder.store, "scratch"), "mnt"));
    if (auto removed = remove_any(join_path(folder.store, "scratch")); !removed) {
        return std::unexpected(from_io(removed.error()));
    }
    if (auto made = mkdir_all_0700(join_path(folder.store, "scratch")); !made) {
        return std::unexpected(from_io(made.error()));
    }
    // The shadow record is read before the git view: buildFolderGitView
    // ensures the shadow repository exists (it is the view's object store),
    // and a folder that lost its store before its first shadow has none.
    RestorePlan plan;
    const bool resumed = path_exists(join_path(plan_dir, "plan.json"));
    if (resumed) {
        auto bytes = ovl::sys::stdfs::read_to_string(join_path(plan_dir, "plan.json"));
        if (!bytes) {
            return std::unexpected(failure(bytes.error(), "read " + join_path(plan_dir, "plan.json")));
        }
        auto read = unmarshal_restore_plan(*bytes);
        if (!read) {
            return std::unexpected(failure(kGoFailure, read.error()));
        }
        plan = std::move(*read);
    }
    if (!resumed) {
        auto shadow = read_restore_shadow(folder);
        if (!shadow) {
            RestoreFailure refused = failure(kRestoreRefusalExit, shadow.error().reason);
            refused.refusal = shadow.error().reason;
            return std::unexpected(refused);
        }
        auto view = build_folder_git_view(folder);
        if (!view) {
            return std::unexpected(from_io(view.error()));
        }
        auto planned = plan_restore(folder, old_base, *shadow);
        if (!planned) {
            return std::unexpected(planned.error());
        }
        plan = std::move(*planned);
    } else {
        auto view = build_folder_git_view(folder);
        if (!view) {
            return std::unexpected(from_io(view.error()));
        }
    }
    WS_KILL_POINT("folder-planned");
    const std::string base = folder.pending ? folder.pending->base : std::string();
    auto applied = apply_restore(folder, plan, base);
    if (!applied) {
        return std::unexpected(applied.error());
    }
    std::string line = restore_job_line(*applied, resumed);
    // keepPlanObjects, then syncBackFolderGitView: the plan's objects into the
    // shadow repository, HEAD and the index back into the folder's repository.
    if (auto kept = keep_plan_objects(folder); !kept) {
        return std::unexpected(from_io(kept.error()));
    }
    if (auto synced = sync_back_folder_git_view(folder, git_view_of(folder)); !synced) {
        return std::unexpected(from_io(synced.error()));
    }
    return line;
}

std::expected<std::string, RestoreJobStderr> run_restore_job(const FolderRecord &folder, std::string_view old_base) {
    auto ran = run_restore(folder, old_base);
    if (!ran) {
        const RestoreFailure &error = ran.error();
        if (!error.refusal.empty()) {
            return std::unexpected(RestoreJobStderr{"folder_rechain: " + error.refusal + "\n", kRestoreRefusalExit});
        }
        if (!error.write_refusal.empty()) {
            return std::unexpected(RestoreJobStderr{"folder_rechain: " + error.write_refusal + "\n", 2});
        }
        return std::unexpected(RestoreJobStderr{error.text + "\n", 1});
    }
    return *ran;
}

} // namespace ws
