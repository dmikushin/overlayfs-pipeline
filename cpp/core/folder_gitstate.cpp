// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder Git-state runner. Port of gitStateRepo's small environment and Git
// helpers in internal/engine/folder_gitstate_go.go.

#include "core/folder_gitstate.hpp"

#include "core/folder_repo.hpp"

#include <algorithm>
#include <sstream>
#include <unordered_set>

namespace ws {
namespace {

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

} // namespace ws
