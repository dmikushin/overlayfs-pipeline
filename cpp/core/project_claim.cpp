// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine git_source.go claim (762-843): the claim path, what
// a project file claims, the reader (JSON array of directories, the legacy
// worktree refusal), the scan over <projects>/*.claim, the overlap refusal
// and the write through atomic_write under the projects lock.

#include "core/project_claim.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <optional>

#include "core/json_go.hpp"
#include "core/lock.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text = {}) { return Fail{errno_value, std::move(text)}; }

std::string join_path(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return std::string(name);
    }
    std::string out(dir);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

// Go's os.MkdirAll(dir, 0700): the mode is applied before umask.
std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == ".") {
        return {};
    }
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        if (i == 1 && path[0] == '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
        if (prefix.empty()) {
            continue;
        }
        if (::mkdir(prefix.c_str(), 0700) == 0) {
            continue;
        }
        if (errno != EEXIST) {
            return fail(errno);
        }
        auto st = ovl::sys::stdfs::metadata(prefix);
        if (!st) {
            return fail(st.error());
        }
        if (!S_ISDIR(st->st_mode)) {
            return fail(ENOTDIR);
        }
    }
    return {};
}

// filepath.Base: the last element, "/" for the root, "." for an empty path.
std::string file_base(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    const std::size_t end = path.find_last_not_of('/');
    if (end == std::string_view::npos) {
        return "/";
    }
    const std::size_t slash = path.find_last_of('/', end);
    const std::size_t start = slash == std::string_view::npos ? 0 : slash + 1;
    return std::string(path.substr(start, end - start + 1));
}

// The byte length of the UTF-8 sequence starting at S[I]: N when S[I..I+N) is
// one complete sequence, 0 when it is an incomplete or invalid one.
std::size_t utf8_len(std::string_view s, std::size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        return 1;
    }
    std::size_t need = 0;
    std::uint32_t cp = 0;
    if ((c & 0xe0) == 0xc0) {
        need = 2;
        cp = c & 0x1fu;
    } else if ((c & 0xf0) == 0xe0) {
        need = 3;
        cp = c & 0x0fu;
    } else if ((c & 0xf8) == 0xf0) {
        need = 4;
        cp = c & 0x07u;
    } else {
        return 0;
    }
    if (i + need > s.size()) {
        return 0;
    }
    for (std::size_t k = 1; k < need; ++k) {
        const auto cont = static_cast<unsigned char>(s[i + k]);
        if ((cont & 0xc0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (cont & 0x3fu);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) ||
        cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
        return 0;
    }
    return need;
}

// strings.ToValidUTF8(s, "\uFFFD"): each run of invalid bytes becomes ONE
// replacement character, not one per byte.
std::string to_valid_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t n = utf8_len(s, i);
        if (n != 0) {
            out.append(s.substr(i, n));
            i += n;
            continue;
        }
        out.append("\xef\xbf\xbd");
        ++i;
        while (i < s.size() && utf8_len(s, i) == 0) {
            ++i;
        }
    }
    return out;
}

// jsonSize (project.go:205): the bytes S takes inside a JSON string
// (encoding/json escapes quotes, backslashes, controls, '<', '>' and '&').
std::size_t json_size(std::string_view s) {
    const std::string quoted = json::Value::string(std::string(s)).dump();
    return quoted.size() - 2;
}

// cutJSON (project.go:191): the longest prefix whose JSON size is <= N, cut
// on a rune boundary after invalid sequences became U+FFFD.
std::string cut_json(std::string_view s, std::size_t n) {
    const std::string valid = to_valid_utf8(s);
    std::size_t size = 0;
    std::size_t i = 0;
    while (i < valid.size()) {
        const std::size_t rune = utf8_len(valid, i);
        size += json_size(std::string_view(valid).substr(i, rune));
        if (size > n) {
            return valid.substr(0, i);
        }
        i += rune;
    }
    return valid;
}

// The Go type name encoding/json uses in "cannot unmarshal X into ...".
const char *go_json_type(const json::Value &value) {
    switch (value.kind()) {
    case json::Value::Kind::Null:
        return "null";
    case json::Value::Kind::Bool:
        return "bool";
    case json::Value::Kind::Int:
        return "number";
    case json::Value::Kind::String:
        return "string";
    case json::Value::Kind::Array:
        return "array";
    case json::Value::Kind::Object:
        return "object";
    }
    return "value";
}

// The claim a JSON array is unmarshalled into, worded as Go words it: the
// whole value, or the element at INDEX of a []string. Measured on go1.27.1:
// "[1]" gives "json: cannot unmarshal number into .0 of type string" and
// "{}" gives "json: cannot unmarshal object into Go value of type []string".
std::string unmarshal_refusal(const json::Value &value, std::optional<std::size_t> index) {
    const std::string type = go_json_type(value);
    if (!index) {
        return "json: cannot unmarshal " + type + " into Go value of type []string";
    }
    return "json: cannot unmarshal " + type + " into ." + std::to_string(*index) + " of type string";
}

} // namespace

std::string clean_path(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    const bool rooted = path.front() == '/';
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        const std::size_t start = i;
        while (i < path.size() && path[i] != '/') {
            ++i;
        }
        if (i == start) {
            continue;
        }
        const std::string_view part = path.substr(start, i - start);
        if (part == ".") {
            continue;
        }
        if (part == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
                continue;
            }
            if (rooted) {
                continue; // "/.." is "/"
            }
        }
        parts.push_back(part);
    }
    std::string out;
    if (rooted) {
        out.push_back('/');
    }
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k != 0) {
            out.push_back('/');
        }
        out.append(parts[k]);
    }
    if (out.empty()) {
        return rooted ? "/" : ".";
    }
    return out;
}

std::string clip_client(std::string_view text) {
    // Go's cutUTF8, measured on go1.27.1: the length check and the "more
    // bytes" count use the ORIGINAL length; the prefix is the valid form's
    // first kClientClip bytes, pulled back to a rune start.
    if (text.size() <= kClientClip) {
        return std::string(text); // len(s) <= n returns s unrepaired, in Go too
    }
    const std::string valid = to_valid_utf8(text);
    std::size_t n = kClientClip;
    while (n > 0 && (static_cast<unsigned char>(valid[n]) & 0xc0) == 0x80) {
        --n;
    }
    return valid.substr(0, n) + "...(" + std::to_string(text.size() - n) + " more bytes)";
}

std::string claim_path(const Layout &layout, std::string_view name) {
    return join_path(layout.projects, std::string(name) + ".claim");
}

std::vector<std::string> claim_claims(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    return {clean_path(path)};
}

bool overlaps_dir(std::string_view a, std::string_view b) {
    if (a == b) {
        return true;
    }
    return a.starts_with(std::string(b) + "/") || b.starts_with(std::string(a) + "/");
}

std::string join_problems(const std::vector<std::string> &problems) {
    std::string out;
    std::size_t size = 0;
    std::size_t listed = 0;
    for (const std::string &problem : problems) {
        std::size_t cost = json_size(problem) + (listed > 0 ? 2u : 0u);
        if (listed == kMaxProblems || (listed > 0 && size + cost > kProblemsBudget)) {
            break;
        }
        std::string text = problem;
        if (listed == 0 && cost > kProblemsBudget) {
            // One problem may quote several clipped values (a path, a root,
            // a pattern): the first is listed cut to the budget.
            static constexpr std::string_view kCut = "...(cut)";
            text = cut_json(problem, kProblemsBudget - kCut.size()) + std::string(kCut);
            cost = json_size(text);
        }
        if (listed > 0) {
            out += "; ";
        }
        out += text;
        size += cost;
        ++listed;
    }
    if (problems.size() > listed) {
        out += "; and " + std::to_string(problems.size() - listed) + " more";
    }
    return out;
}

std::expected<ClaimFile, IoError> read_claim(std::string_view path) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return fail(data.error());
    }
    auto parsed = json::parse(*data);
    if (!parsed) {
        return fail(EINVAL, "up: read the claim " + std::string(path) + ": " + parsed.error());
    }
    ClaimFile out;
    out.base = file_base(path);
    if (parsed->is_null()) {
        return out; // encoding/json accepts null into a slice: an empty one
    }
    if (!parsed->is_array()) {
        return fail(EINVAL, "up: read the claim " + std::string(path) + ": " + unmarshal_refusal(*parsed, std::nullopt));
    }
    const std::vector<json::Value> &items = parsed->array();
    std::optional<std::size_t> bad;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const json::Value &item = items[i];
        if (!item.is_null() && item.kind() != json::Value::Kind::String) {
            if (!bad) {
                bad = i;
            }
            continue; // Go keeps decoding and reports the FIRST bad element
        }
        out.dirs.push_back(item.is_null() ? std::string() : item.str());
    }
    if (bad) {
        return fail(EINVAL, "up: read the claim " + std::string(path) + ": " + unmarshal_refusal(items[*bad], bad));
    }
    for (const std::string &entry : out.dirs) {
        if (entry.starts_with(kLegacyWorktreeClaimPrefix)) {
            return fail(EINVAL, "up: the claim " + out.base + " holds \"" + clip_client(entry) +
                                    "\", an entry of the retired worktree mode; no command writes it any "
                                    "more: remove that entry from the file (it names no directory a project "
                                    "may claim), then run up again");
        }
    }
    return out;
}

std::expected<std::vector<ClaimFile>, IoError> list_claims(const Layout &layout) {
    std::vector<ClaimFile> out;
    if (layout.projects.empty()) {
        return out; // filepath.Glob of an empty pattern matches nothing
    }
    auto entries = ovl::sys::stdfs::read_dir(layout.projects);
    if (!entries) {
        if (entries.error() == ENOENT) {
            return out; // Glob over a missing directory matches nothing
        }
        return fail(entries.error());
    }
    std::vector<std::string> paths;
    static constexpr std::string_view kSuffix = ".claim";
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        if (entry.name.size() <= kSuffix.size() ||
            entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        if (entry.name.front() == '.') {
            continue; // filepath.Match: a leading '.' is not matched by '*'
        }
        paths.push_back(entry.path);
    }
    // Glob returns the matches in lexical order.
    std::sort(paths.begin(), paths.end());
    for (const std::string &path : paths) {
        auto claim = read_claim(path);
        if (!claim) {
            return std::unexpected(claim.error());
        }
        out.push_back(std::move(*claim));
    }
    return out;
}

std::expected<std::vector<std::string>, IoError> claim_overlaps(
    const std::vector<std::string> &mine, const std::vector<ClaimFile> &claimed,
    const std::vector<ClaimedProject> &js, std::string_view project) {
    std::vector<ClaimFile> all = claimed;
    for (const ClaimedProject &recorded : js) {
        const std::string base = recorded.first + ".claim";
        const bool present = std::any_of(all.begin(), all.end(),
                                         [&base](const ClaimFile &f) { return f.base == base; });
        if (!present) {
            all.push_back(ClaimFile{base, recorded.second});
        }
    }
    std::vector<std::string> problems;
    for (const ClaimFile &other : all) {
        std::string other_name = other.base;
        static constexpr std::string_view kSuffix = ".claim";
        if (other_name.ends_with(kSuffix)) {
            other_name.resize(other_name.size() - kSuffix.size());
        }
        if (other_name == project) {
            continue;
        }
        for (const std::string &dir : mine) {
            for (const std::string &their : other.dirs) {
                if (overlaps_dir(dir, their)) {
                    problems.push_back(clip_client(dir) + " overlaps the claim of project " +
                                       clip_client(other_name) + ": " + clip_client(their));
                }
            }
        }
    }
    return problems;
}

std::expected<void, IoError> claim(const Layout &layout, const std::vector<ClaimedProject> &js,
                                   std::string_view project, std::string_view path,
                                   std::chrono::milliseconds lock_timeout) {
    const std::string locks = join_path(layout.state, "locks");
    if (auto made = mkdir_all_0700(locks); !made) {
        return std::unexpected(made.error());
    }
    auto lock = ovl::sys::stdfs::open(join_path(locks, "projects.lock"), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (!lock) {
        return fail(lock.error(), "open projects lock: " + ovl::sys::stdfs::io_error_text(lock.error()));
    }
    if (auto held = lock_within(lock->as_raw_fd(), LockMode::Exclusive, lock_timeout, "projects",
                                join_path(locks, "projects.lock"));
        !held) {
        return std::unexpected(held.error());
    }
    auto claimed = list_claims(layout);
    if (!claimed) {
        return std::unexpected(claimed.error());
    }
    const std::vector<std::string> mine = claim_claims(path);
    auto problems = claim_overlaps(mine, *claimed, js, project);
    if (!problems) {
        return std::unexpected(problems.error());
    }
    if (!problems->empty()) {
        return fail(EINVAL, "up: " + join_problems(*problems));
    }
    // claims() returns a nil slice when the file names no path. encoding/json
    // marshals a nil slice as null, not []. An empty vector here is that nil.
    const std::string body = mine.empty() ? "null" : json::Value::strings(mine).dump();
    if (auto wrote = atomic_write(claim_path(layout, project), body); !wrote) {
        return std::unexpected(wrote.error());
    }
    return {};
}

} // namespace ws
