// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder Git-state runner. Port of gitStateRepo's small environment and Git
// helpers in internal/engine/folder_gitstate_go.go.

#include "core/folder_gitstate.hpp"

#include "core/folder_repo.hpp"
#include "core/folder_overlay.hpp"
#include "core/folder_rechain.hpp"
#include "core/json_go.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sstream>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace ws {
namespace {

constexpr std::array<std::string_view, 7> kGitStateBusy = {
    "MERGE_HEAD", "rebase-merge", "rebase-apply", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "sequencer",
};

bool json_equal(const json::Value &a, const json::Value &b) {
    if (a.kind() != b.kind()) {
        return false;
    }
    switch (a.kind()) {
    case json::Value::Kind::Null:
        return true;
    case json::Value::Kind::Bool:
        return a.boolean() == b.boolean();
    case json::Value::Kind::Int:
        return a.integer() == b.integer();
    case json::Value::Kind::String:
        return a.str() == b.str();
    case json::Value::Kind::Array:
        if (a.array().size() != b.array().size()) return false;
        for (std::size_t i = 0; i < a.array().size(); ++i) if (!json_equal(a.array()[i], b.array()[i])) return false;
        return true;
    case json::Value::Kind::Object:
        if (a.object().size() != b.object().size()) return false;
        for (const auto &[key, value] : a.object()) {
            const json::Value *other = b.field(key);
            if (other == nullptr || !json_equal(value, *other)) return false;
        }
        return true;
    }
    return false;
}

std::string trim_space(std::string text) {
    const auto space = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    };
    while (!text.empty() && space(static_cast<unsigned char>(text.front()))) {
        text.erase(text.begin());
    }
    while (!text.empty() && space(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    return text;
}

std::string join_args(const std::vector<std::string> &args) {
    std::string joined;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i != 0) {
            joined.push_back(' ');
        }
        joined += args[i];
    }
    return joined;
}

std::vector<std::string> fields(std::string_view text) {
    std::istringstream in{std::string(text)};
    std::vector<std::string> out;
    std::string item;
    while (in >> item) {
        out.push_back(std::move(item));
    }
    return out;
}

void env_set(std::vector<std::string> &env, std::string_view key, std::string_view value) {
    const std::string prefix = std::string(key) + "=";
    for (std::string &entry : env) {
        if (entry.rfind(prefix, 0) == 0) {
            entry = prefix + std::string(value);
            return;
        }
    }
    env.push_back(prefix + std::string(value));
}

std::expected<std::string, IoError> read_file_no_follow(std::string_view root, std::string_view relative) {
    const int root_fd = ::open(std::string(root).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_fd < 0) {
        return std::unexpected(IoError(errno, "open " + std::string(root)));
    }
    open_how how {};
    how.flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    const int fd = static_cast<int>(::syscall(SYS_openat2, root_fd, std::string(relative).c_str(), &how, sizeof(how)));
    const int open_error = errno;
    ::close(root_fd);
    if (fd < 0) {
        return std::unexpected(IoError(open_error, "open " + std::string(relative)));
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        const int error = errno;
        ::close(fd);
        return std::unexpected(IoError(error, "fstat " + std::string(relative)));
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        return std::unexpected(IoError(EINVAL, "open " + std::string(relative)));
    }
    std::string data;
    char buffer[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n > 0) {
            data.append(buffer, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            ::close(fd);
            return data;
        }
        if (errno == EINTR) {
            continue;
        }
        const int error = errno;
        ::close(fd);
        return std::unexpected(IoError(error, "read " + std::string(relative)));
    }
}

std::vector<std::string> split_nul(std::string_view text) {
    std::vector<std::string> out;
    std::size_t begin = 0;
    while (begin < text.size()) {
        const std::size_t end = text.find('\0', begin);
        out.emplace_back(text.substr(begin, end == std::string_view::npos ? text.size() - begin : end - begin));
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return out;
}

} // namespace

std::vector<std::string> GitStateRepo::env(std::string_view index) const {
    std::vector<std::string> out = folder_git_env(gitdir, alternates);
    env_set(out, "GIT_OBJECT_DIRECTORY", objects);
    env_set(out, "GIT_NO_LAZY_FETCH", "1");
    env_set(out, "GIT_NO_REPLACE_OBJECTS", "1");
    if (!work.empty()) {
        env_set(out, "GIT_WORK_TREE", work);
    }
    if (!index.empty()) {
        env_set(out, "GIT_INDEX_FILE", index);
    }
    return out;
}

std::expected<std::string, IoError> GitStateRepo::git(std::string_view input, std::string_view index,
                                                       const std::vector<std::string> &args) const {
    const GitRan ran = service_git_run(service_git_argv(*folder, args), env(index), input);
    if (ran.code != 0) {
        const std::string status = ran.code < 0 ? "signal " + std::to_string(-ran.code)
                                                : "exit status " + std::to_string(ran.code);
        return std::unexpected(IoError(ran.code < 0 ? 5 : ran.code,
                                       "folder " + folder->id + ": git " + join_args(args) + ": " + status + ": " +
                                           trim_space(ran.err)));
    }
    return trim_space(ran.out);
}

std::string GitStateRepo::optional(const std::vector<std::string> &args) const {
    auto out = git({}, {}, args);
    return out ? *out : std::string();
}

std::string GitStateRepo::rev(std::string_view spec) const {
    return optional({"rev-parse", "--verify", "-q", std::string(spec)});
}

std::vector<std::string> GitStateRepo::stash() const {
    std::vector<std::string> out = fields(optional({"reflog", "show", "--format=%H", "refs/stash", "--"}));
    out.push_back(rev("refs/stash"));
    return git_state_unique_strings(out);
}

std::vector<std::string> GitStateRepo::notes() const {
    return fields(optional({"for-each-ref", "--format=%(objectname)", "refs/notes"}));
}

std::vector<std::string> git_state_unique_strings(const std::vector<std::string> &in) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const std::string &item : in) {
        if (!item.empty() && seen.insert(item).second) {
            out.push_back(item);
        }
    }
    return out;
}

std::string git_state_first_n(std::string_view text, std::size_t n) {
    return std::string(text.substr(0, std::min(text.size(), n)));
}

std::string git_state_waiting(std::string_view what) {
    return std::string(what) +
           ": not in the service's repositories (the shadow repository, the canonical objects); the engine does not "
           "read the client's object store, so the folder waits for its next request, whose pack delivers them (ruling F8)";
}

std::expected<std::vector<GitStateEdit>, IoError> git_state_hidden(const GitStateRepo &repo, std::string_view view,
                                                                    std::string_view prefix) {
    auto listed = repo.git({}, {}, {"ls-files", "-s", "-z"});
    if (!listed) {
        return std::unexpected(listed.error());
    }
    struct Stage { std::string mode; std::string oid; };
    std::unordered_map<std::string, Stage> stage;
    for (const std::string &item : split_nul(*listed)) {
        const std::size_t tab = item.find('\t');
        if (tab == std::string::npos) {
            continue;
        }
        const std::vector<std::string> meta = fields(std::string_view(item).substr(0, tab));
        if (meta.size() >= 2) {
            stage.emplace(item.substr(tab + 1), Stage{meta[0], meta[1]});
        }
    }
    auto flagged = repo.git({}, {}, {"ls-files", "-v", "-z"});
    if (!flagged) {
        return std::unexpected(flagged.error());
    }
    std::vector<GitStateEdit> out;
    for (const std::string &item : split_nul(*flagged)) {
        if (item.size() <= 2 || (item.front() >= 'A' && item.front() <= 'Z' && item.front() != 'S')) {
            continue;
        }
        const std::string path = item.substr(2);
        const auto entry = stage.find(path);
        if (entry == stage.end()) {
            continue;
        }
        const std::string full = prefix.empty() ? path : std::string(prefix) + "/" + path;
        auto data = read_file_no_follow(view, full);
        if (!data) {
            if (data.error().errno_value == ENOENT) {
                continue;
            }
            return std::unexpected(data.error());
        }
        auto oid = repo.git(*data, {}, {"hash-object", "--no-filters", "--stdin"});
        if (!oid) {
            return std::unexpected(oid.error());
        }
        if (*oid != entry->second.oid) {
            out.push_back(GitStateEdit{full, entry->second.mode, std::move(*data)});
        }
    }
    return out;
}

std::unordered_set<std::string> git_state_patch_ids(const GitStateRepo &repo, const std::vector<std::string> &commits) {
    if (commits.empty()) {
        return {};
    }
    std::string input;
    for (const std::string &commit : commits) {
        input += commit;
        input.push_back('\n');
    }
    auto diff = repo.git(input, {}, {"diff-tree", "-p", "--no-renames", "--stdin"});
    if (!diff) {
        return {};
    }
    auto ids = repo.git(*diff, {}, {"patch-id", "--verbatim"});
    if (!ids) {
        return {};
    }
    std::unordered_set<std::string> out;
    std::istringstream lines(*ids);
    std::string line;
    while (std::getline(lines, line)) {
        const std::vector<std::string> fields_of_line = fields(line);
        if (fields_of_line.size() == 2) {
            out.insert(fields_of_line[0]);
        }
    }
    return out;
}

bool git_state_landed(const GitStateRepo &repo, std::string_view commit, std::string_view published,
                      std::string_view published_tree, const std::unordered_set<std::string> &published_ids) {
    for (const std::string &id : git_state_patch_ids(repo, {std::string(commit)})) {
        if (published_ids.contains(id)) {
            return true;
        }
    }
    const std::string parent = repo.rev(std::string(commit) + "^1");
    if (parent.empty() || published_tree.empty()) {
        return false;
    }
    auto merged = repo.git({}, {}, {"merge-tree", "--write-tree", "--merge-base=" + parent,
                                    std::string(published), std::string(commit)});
    if (!merged) {
        return false;
    }
    const std::size_t newline = merged->find('\n');
    return merged->substr(0, newline) == published_tree;
}

std::vector<std::string> git_state_missing(const GitStateRepo &repo, const std::vector<std::string> &tips,
                                           std::string_view published) {
    const std::vector<std::string> unique = git_state_unique_strings(tips);
    if (unique.empty()) {
        return {};
    }
    std::string input;
    for (const std::string &tip : unique) {
        input += tip;
        input.push_back('\n');
    }
    auto checked = repo.git(input, {}, {"cat-file", "--batch-check"});
    if (!checked) {
        return unique;
    }
    std::vector<std::string> missing;
    std::istringstream lines(*checked);
    std::string line;
    while (std::getline(lines, line)) {
        constexpr std::string_view suffix = " missing";
        if (line.size() >= suffix.size() && line.ends_with(suffix)) {
            const std::size_t space = line.find(' ');
            if (space != std::string::npos) {
                missing.push_back(line.substr(0, space));
            }
        }
    }
    if (!missing.empty()) {
        return missing;
    }
    if (!published.empty()) {
        input += "^";
        input += published;
        input.push_back('\n');
    }
    auto walked = repo.git(input, {}, {"rev-list", "--objects", "--missing=print", "--stdin"});
    if (!walked) {
        return {"(rev-list: " + walked.error().to_string() + ")"};
    }
    std::istringstream objects(*walked);
    while (std::getline(objects, line)) {
        if (!line.empty() && line.front() == '?') {
            missing.push_back(line.substr(1));
        }
    }
    return missing;
}

std::string git_state_own(const GitStateRepo &repo, const std::vector<std::string> &tips, std::string_view published) {
    if (tips.empty()) {
        return {};
    }
    std::string input;
    for (const std::string &tip : tips) {
        input += tip;
        input.push_back('\n');
    }
    if (!published.empty()) {
        input += "^";
        input += published;
        input.push_back('\n');
    }
    auto listed = repo.git(input, {}, {"rev-list", "--reverse", "--topo-order", "--format=%T %P%n%s", "--stdin"});
    if (!listed) {
        return "?";
    }
    std::vector<std::string> lines;
    std::istringstream stream(*listed);
    std::string line;
    while (std::getline(stream, line)) {
        lines.push_back(std::move(line));
    }
    std::unordered_set<std::string> own;
    const std::string published_tree = published.empty() ? std::string() : repo.rev(std::string(published) + "^{tree}");
    std::unordered_set<std::string> published_ids;
    bool have_published_ids = false;
    constexpr std::string_view rechain_subject = "folder rechain onto ";
    for (std::size_t i = 0; i + 2 < lines.size(); i += 3) {
        const std::vector<std::string> header = fields(lines[i]);
        const std::vector<std::string> meta = fields(lines[i + 1]);
        if (header.size() < 2 || meta.empty()) {
            continue;
        }
        const std::string &oid = header[1];
        const bool recreate = lines[i + 2].starts_with(rechain_subject) && meta.size() == 3 && !own.contains(meta[1]) &&
                              repo.rev(meta[2] + "^{tree}") == meta[0];
        if (recreate) {
            continue;
        }
        if (!published.empty()) {
            if (!have_published_ids) {
                std::string side_input = std::string(published) + "\n";
                for (const std::string &tip : tips) {
                    side_input += "^" + tip + "\n";
                }
                auto side_result = repo.git(side_input, {}, {"rev-list", "--no-merges", "--stdin"});
                published_ids = side_result ? git_state_patch_ids(repo, fields(*side_result)) : std::unordered_set<std::string>{};
                have_published_ids = true;
            }
            if (git_state_landed(repo, oid, published, published_tree, published_ids)) {
                continue;
            }
        }
        own.insert(oid);
        return oid;
    }
    return {};
}

std::expected<void, IoError> git_state_submodules(const GitStateRepo &top, std::string_view view,
                                                  std::vector<GitStateParent> &parents,
                                                  std::vector<std::string> &work) {
    auto listed = top.git({}, {}, {"ls-files", "-s", "-z"});
    if (!listed) {
        return std::unexpected(listed.error());
    }
    for (const std::string &line : split_nul(*listed)) {
        if (!line.starts_with("160000 ")) {
            continue;
        }
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            continue;
        }
        const std::vector<std::string> meta = fields(std::string_view(line).substr(0, tab));
        if (meta.size() < 2) {
            continue;
        }
        const std::string path = line.substr(tab + 1);
        const std::string gitlink = meta[1];
        struct stat st {};
        if (::lstat((std::string(view) + "/" + path + "/.git").c_str(), &st) != 0 && errno == ENOENT) {
            continue;
        }
        const std::string gitdir = top.gitdir + "/modules/" + path;
        if (::stat((gitdir + "/HEAD").c_str(), &st) != 0) {
            work.push_back("the submodule " + path + " is checked out but its repository is not in the folder's");
            continue;
        }
        std::vector<std::string> alternates = {gitdir + "/objects"};
        alternates.insert(alternates.end(), top.alternates.begin(), top.alternates.end());
        GitStateRepo sub{top.folder, gitdir, std::string(view) + "/" + path, top.objects, std::move(alternates)};
        const std::string head = sub.rev("HEAD^{commit}");
        if (head != gitlink) {
            work.push_back("the submodule " + path + " is at " + git_state_first_n(head, 12) +
                           ", not at its recorded " + git_state_first_n(gitlink, 12));
        }
        const std::string status = sub.optional({"status", "--porcelain", "--untracked-files=all", "--ignore-submodules=all"});
        if (!status.empty()) {
            std::size_t count = 1;
            count += static_cast<std::size_t>(std::count(status.begin(), status.end(), '\n'));
            work.push_back(std::to_string(count) + " changed or untracked paths in the submodule " + path);
        }
        const std::vector<std::string> stash = sub.stash();
        for (const std::string &oid : stash) {
            parents.push_back({oid, "stash:" + path});
        }
        if (!stash.empty()) {
            work.push_back("a stash in the submodule " + path);
        }
        if (!sub.notes().empty()) {
            work.push_back("notes in the submodule " + path);
        }
        for (const std::string_view marker : kGitStateBusy) {
            if (::lstat((gitdir + "/" + std::string(marker)).c_str(), &st) == 0) {
                work.push_back("an operation in progress in the submodule " + path + " (" + std::string(marker) + ")");
            }
        }
        auto edits = git_state_hidden(sub, view, path);
        if (!edits) {
            return std::unexpected(edits.error());
        }
        if (!edits->empty()) {
            work.push_back(std::to_string(edits->size()) + " hidden edits in the submodule " + path);
        }
    }
    return {};
}

std::expected<GitStateResult, IoError> folder_git_state(const FolderRecord &folder, std::string_view fuse_bin) {
    GitStateResult report;
    const std::string scratch = folder.store + "/scratch-gitstate";
    const std::string view = scratch + "/view";
    (void)unmount_quiet(view);
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    if (ec) {
        return std::unexpected(IoError(ec.value()));
    }
    std::filesystem::create_directories(scratch + "/objects/info", ec);
    std::filesystem::create_directories(view, ec);
    if (ec) {
        return std::unexpected(IoError(ec.value(), "create " + scratch));
    }
    struct Guard {
        std::string scratch, view;
        ~Guard() { (void)unmount_quiet(view); std::error_code e; std::filesystem::remove_all(scratch, e); }
    } guard{scratch, view};
    auto gitview = build_folder_git_view(folder);
    if (!gitview) return std::unexpected(gitview.error());
    auto mask = overlay_gitfile_mask(folder_upper(folder), *gitview, scratch, folder.build_dirs);
    if (!mask) return std::unexpected(mask.error());
    std::vector<std::string> lowers = {folder_upper(folder)};
    lowers.insert(lowers.end(), folder.lowers.begin(), folder.lowers.end());
    if (!mask->empty()) lowers.insert(lowers.begin(), *mask);
    std::string lowerdir;
    for (const auto &lower : lowers) { if (!lowerdir.empty()) lowerdir += ':'; lowerdir += lower; }
    auto mounted = mount_view(std::string(fuse_bin), folder.id, view, "lowerdir=" + lowerdir);
    if (!mounted) return std::unexpected(mounted.error());
    const std::string shadow = shadow_repo(folder);
    std::vector<std::string> alts = {*gitview + "/objects", shadow + "/objects", folder.git->canonical + "/objects"};
    const auto all_alts = folder_alternates(folder);
    if (all_alts.size() > 1) alts.insert(alts.end(), all_alts.begin() + 1, all_alts.end());
    GitStateRepo top{&folder, *gitview, view, scratch + "/objects", alts};
    const std::string ref = std::string(kGitStateRef) + folder.id;
    std::vector<std::string> tips = {top.rev("HEAD"), top.rev("refs/stash")};
    const auto stash = top.stash(); tips.insert(tips.end(), stash.begin(), stash.end());
    const auto reflog0 = fields(top.optional({"reflog", "show", "--format=%H", "HEAD", "--"})); tips.insert(tips.end(), reflog0.begin(), reflog0.end());
    const auto notes0 = top.notes(); tips.insert(tips.end(), notes0.begin(), notes0.end());
    const std::string published = folder.pending ? folder.pending->base : std::string();
    const auto missing = git_state_missing(top, tips, published);
    if (!missing.empty()) {
        std::string what = "objects of HEAD, its reflog, the branches, tags, notes or stash (";
        for (std::size_t i = 0; i < std::min<std::size_t>(3, missing.size()); ++i) { if (i) what += ", "; what += missing[i]; }
        report.waiting = git_state_waiting(what + ")");
        return report;
    }
    const std::string head = top.rev("HEAD^{commit}");
    std::vector<GitStateParent> parents;
    std::vector<std::string> work;
    for (const auto &oid : stash) parents.push_back({oid, "stash"});
    if (!stash.empty()) work.push_back(std::to_string(stash.size()) + " stash entries");
    std::string busy;
    for (const std::string_view marker : kGitStateBusy) {
        struct stat st {};
        if (::lstat((*gitview + "/" + std::string(marker)).c_str(), &st) == 0) { if (!busy.empty()) busy += ", "; busy += marker; }
    }
    if (!busy.empty()) work.push_back("an operation in progress (" + busy + ")");
    if (!notes0.empty()) { work.push_back("notes (refs/notes)"); for (const auto &oid : notes0) parents.push_back({oid, "notes"}); }
    auto edits = git_state_hidden(top, view, {}); if (!edits) return std::unexpected(edits.error());
    if (!edits->empty()) { std::string names; for (std::size_t i = 0; i < std::min<std::size_t>(3, edits->size()); ++i) { if (i) names += " "; names += (*edits)[i].path; } work.push_back(std::to_string(edits->size()) + " edits hidden by assume-unchanged or skip-worktree, e.g. [" + names + "]"); }
    for (const auto &oid : reflog0) if (oid != head) parents.push_back({oid, "reflog"});
    std::vector<std::string> own_tips = {head}; const auto branches = fields(top.optional({"for-each-ref", "--format=%(objectname)", "refs/heads", "refs/tags"})); own_tips.insert(own_tips.end(), branches.begin(), branches.end()); own_tips.insert(own_tips.end(), reflog0.begin(), reflog0.end());
    const std::string mine = git_state_own(top, git_state_unique_strings(own_tips), published);
    if (!mine.empty()) work.push_back("commit " + git_state_first_n(mine, 12) + " is not on the published line (HEAD, a branch, a tag or HEAD's reflog reaches it)");
    auto subs = git_state_submodules(top, view, parents, work); if (!subs) return std::unexpected(subs.error());
    const std::string index = scratch + "/index-edits";
    for (const auto &edit : *edits) { auto oid = top.git(edit.data, {}, {"hash-object", "-w", "--no-filters", "--stdin"}); if (!oid) return std::unexpected(oid.error()); auto updated = top.git({}, index, {"update-index", "--add", "--cacheinfo", edit.mode + "," + *oid + "," + edit.path}); if (!updated) return std::unexpected(updated.error()); }
    auto tree = edits->empty() ? top.git({}, {}, {"mktree"}) : top.git({}, index, {"write-tree"}); if (!tree) return std::unexpected(tree.error());
    GitStateRepo state{&folder, shadow, {}, scratch + "/objects", alts};
    std::vector<json::Value> parent_json; for (const auto &p : parents) parent_json.push_back(json::Value::object({{"oid", json::Value::string(p.oid)}, {"role", json::Value::string(p.role)}}));
    const std::string record = json::Value::object({{"folder", json::Value::string(folder.id)}, {"head", json::Value::string(head)}, {"parents", json::Value::array(std::move(parent_json))}, {"work", json::Value::strings(work)}}).dump();
    const std::string prev = state.rev(ref);
    if (!prev.empty()) {
        const std::string body = state.optional({"cat-file", "commit", prev});
        const auto split = body.find("\n\n");
        if (split != std::string::npos) {
            const auto old = json::parse(std::string_view(body).substr(split + 2));
            const auto fresh = json::parse(record);
            if (old && fresh && json_equal(*old, *fresh) && state.rev(prev + "^{tree}") == *tree) {
                report.work = std::move(work);
                report.commit = prev;
                report.unchanged = true;
                return report;
            }
        }
    }
    std::vector<std::string> args = {"commit-tree", *tree}; for (const auto &p : parents) { args.push_back("-p"); args.push_back(p.oid); }
    auto commit = state.git(record + "\n", {}, args); if (!commit) return std::unexpected(commit.error());
    std::filesystem::create_directories(shadow + "/objects/pack", ec); if (ec) return std::unexpected(IoError(ec.value()));
    std::string revs = *commit + "\n"; for (const std::string &q : {published, prev}) if (!q.empty()) revs += "^" + q + "\n";
    std::vector<std::string> pack_env = folder_git_env(shadow, [&] { std::vector<std::string> x = {scratch + "/objects"}; x.insert(x.end(), alts.begin(), alts.end()); return x; }()); env_set(pack_env, "GIT_OBJECT_DIRECTORY", shadow + "/objects");
    const GitRan packed = service_git_run(service_git_argv(folder, {"-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs", "--honor-pack-keep", "-q", shadow + "/objects/pack/pack"}), pack_env, revs);
    if (packed.code != 0) {
        const std::string status = packed.code == -SIGKILL ? "signal: killed"
                                                           : "exit status " + std::to_string(packed.code);
        return std::unexpected(IoError(packed.code, "folder " + folder.id + ": pack git state: " + status));
    }
    args = {"-c", "core.fsync=all", "update-ref", "-m", "gitstate", ref, *commit}; if (!prev.empty()) args.push_back(prev);
    auto updated = state.git({}, {}, args); if (!updated) return std::unexpected(updated.error());
    report.work = std::move(work); report.commit = *commit; return report;
}

} // namespace ws
