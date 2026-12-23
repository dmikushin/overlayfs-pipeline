// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/walk_dir.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <string_view>

#include "core/path_util.hpp"

namespace ws {
namespace {

std::expected<Walk, IoError> walk_entry(const std::string &path, const std::string &name, bool is_dir,
                                        const WalkFn &fn) {
    auto said = fn({path, name, is_dir, nullptr});
    if (!said || *said != Walk::Continue) {
        return said && *said == Walk::SkipDir && is_dir ? Walk::Continue : said;
    }
    if (!is_dir) {
        return Walk::Continue;
    }
    auto names = read_names(path);
    if (!names) {
        const IoError unread(names.error(), go_path_error("open", path, names.error()));
        said = fn({path, name, is_dir, &unread});
        return said && *said == Walk::SkipDir ? Walk::Continue : said;
    }
    for (const std::string &child : *names) {
        const std::string child_path = join_path(path, child);
        struct stat st {};
        const bool child_dir = ::lstat(child_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        said = walk_entry(child_path, child, child_dir, fn);
        if (!said || *said == Walk::SkipAll) {
            return said;
        }
        if (*said == Walk::SkipDir) {
            break;
        }
    }
    return Walk::Continue;
}

std::string base_of(const std::string &path) { return path.substr(path.rfind('/') + 1); }

} // namespace

std::expected<std::vector<std::string>, int> read_names(const std::string &dir) {
    DIR *handle = ::opendir(dir.c_str());
    if (handle == nullptr) {
        return std::unexpected(errno);
    }
    std::vector<std::string> names;
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(handle);
        if (entry == nullptr) {
            const int err = errno;
            ::closedir(handle);
            if (err != 0) {
                return std::unexpected(err);
            }
            break;
        }
        const std::string_view name(entry->d_name);
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::expected<void, IoError> walk_dir(const std::string &root, const WalkFn &fn) {
    struct stat st {};
    std::expected<Walk, IoError> said = Walk::Continue;
    if (::lstat(root.c_str(), &st) != 0) {
        const IoError missing(errno, go_path_error("lstat", root, errno));
        said = fn({root, base_of(root), false, &missing});
    } else {
        said = walk_entry(root, base_of(root), S_ISDIR(st.st_mode), fn);
    }
    if (!said) {
        return std::unexpected(said.error());
    }
    return {};
}

} // namespace ws
