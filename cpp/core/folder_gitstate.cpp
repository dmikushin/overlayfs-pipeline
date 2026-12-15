// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder Git-state runner. Port of gitStateRepo's small environment and Git
// helpers in internal/engine/folder_gitstate_go.go.

#include "core/folder_gitstate.hpp"

#include "core/folder_repo.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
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
