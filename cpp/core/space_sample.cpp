// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sampler (port of the sampling functions of internal/engine/spaceloop.go;
// see space_sample.hpp for the slice). Each function keeps Go's own steps in
// order, and its parsers are Go's: strconv.ParseUint(TrimSpace(s), 10, 64),
// strconv.Atoi(TrimSpace(s)), strconv.ParseFloat(fields[0], 64), strings.Fields
// and strings.Split(s, "\n"), and filepath.Join of the parts below.

#include "core/space_sample.hpp"

#include <dirent.h>
#include <fcntl.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <string>
#include <tuple>
#include <utility>

#include "core/path_util.hpp"
#include "core/store_loss.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// ------------------------------------------------------------ Go's strings

/// unicode.IsSpace: the Unicode White_Space property (strings.TrimSpace).
bool is_go_space(char32_t r) {
    return r == U'\t' || r == U'\n' || r == U'\v' || r == U'\f' || r == U'\r' || r == U' ' || r == U'\u0085' ||
           r == U'\u00a0' || r == U'\u1680' || (r >= U'\u2000' && r <= U'\u200a') || r == U'\u2028' ||
           r == U'\u2029' || r == U'\u202f' || r == U'\u205f' || r == U'\u3000';
}

/// The rune at I and its width; RuneError (1) for invalid UTF-8, as
/// utf8.DecodeRuneInString.
std::pair<char32_t, std::size_t> decode_rune(std::string_view s, std::size_t i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        return {c, 1};
    }
    std::size_t n = 0;
    char32_t r = 0;
    if ((c & 0xe0) == 0xc0) {
        n = 2;
        r = c & 0x1f;
    } else if ((c & 0xf0) == 0xe0) {
        n = 3;
        r = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
        n = 4;
        r = c & 0x07;
    } else {
        return {0xfffd, 1};
    }
    if (i + n > s.size()) {
        return {0xfffd, 1};
    }
    for (std::size_t k = 1; k < n; ++k) {
        const unsigned char cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xc0) != 0x80) {
            return {0xfffd, 1};
        }
        r = (r << 6) | (cc & 0x3f);
    }
    return {r, n};
}

/// strings.TrimSpace.
std::string_view trim_go_space(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size()) {
        const auto [r, n] = decode_rune(s, start);
        if (!is_go_space(r)) {
            break;
        }
        start += n;
    }
    std::size_t end = s.size();
    while (end > start) {
        // The last rune: walk back to a lead byte (or the RuneError byte).
        std::size_t back = end - 1;
        while (back > start && (static_cast<unsigned char>(s[back]) & 0xc0) == 0x80) {
            --back;
        }
        const auto [r, n] = decode_rune(s, back);
        if (!is_go_space(r)) {
            break;
        }
        end = back;
    }
    return s.substr(start, end - start);
}

/// strings.Fields: runs of whitespace (unicode.IsSpace) and the text between.
std::vector<std::string_view> fields(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto [r, n] = decode_rune(s, i);
        if (!is_go_space(r)) {
            break;
        }
        i += n;
    }
    std::size_t start = i;
    while (i < s.size()) {
        const auto [r, n] = decode_rune(s, i);
        if (is_go_space(r)) {
            out.push_back(s.substr(start, i - start));
            i += n;
            while (i < s.size()) {
                const auto [r2, n2] = decode_rune(s, i);
                if (!is_go_space(r2)) {
                    break;
                }
                i += n2;
            }
            start = i;
            continue;
        }
        i += n;
    }
    if (start < s.size()) {
        out.push_back(s.substr(start));
    }
    return out;
}

/// strings.Split(s, "\n"): a trailing newline yields a last "" element.
std::vector<std::string_view> split_lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t nl = s.find('\n', start);
        if (nl == std::string_view::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
}

// ------------------------------------------------------------ Go's strconv

bool is_decimal(char c) { return c >= '0' && c <= '9'; }

/// strconv.ParseUint(S, 10, 64); nullopt when Go reports an error.
std::optional<uint64_t> parse_uint(std::string_view s) {
    if (s.empty() || !is_decimal(s.front())) {
        return std::nullopt;
    }
    uint64_t v = 0;
    const auto parsed = std::from_chars(s.data(), s.data() + s.size(), v);
    if (parsed.ec != std::errc() || parsed.ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return v;
}

/// strconv.Atoi(S) on a 64-bit platform: an optional sign and decimal digits,
/// within int's range; nullopt on error.
std::optional<int> parse_int(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    const bool neg = s.front() == '-';
    const std::string_view digits = (neg || s.front() == '+') ? s.substr(1) : s;
    const std::optional<uint64_t> mag = parse_uint(digits);
    if (!mag) {
        return std::nullopt;
    }
    if (neg) {
        if (*mag > static_cast<uint64_t>(std::numeric_limits<int>::max()) + 1) {
            return std::nullopt;
        }
        return *mag == static_cast<uint64_t>(std::numeric_limits<int>::max()) + 1
                   ? std::numeric_limits<int>::min()
                   : -static_cast<int>(*mag);
    }
    if (*mag > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    return static_cast<int>(*mag);
}

/// strconv.ParseFloat(S, 64) as Go 1.27 reads it, measured 2026-12-14 with
/// `go run` on this host (recorded in tests/testdata/space-sample/go-numbers.out):
/// "0x1p-2" is 0.25, "infinity" is +Inf, "1_000.5" is 1000.5, and "1,5", "1e"
/// and "0.00avg60" are errors. nullopt on error. C's strtod accepts what Go
/// accepts here (decimal and hexadecimal floats, inf/infinity/nan in any case)
/// and refuses what Go refuses; Go's '_' separators between digits are removed
/// first, and any other underscore is an error, as in Go.
std::optional<double> parse_float(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    std::string text;
    text.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_' && i > 0 && i + 1 < s.size() && is_decimal(s[i - 1]) &&
            (is_decimal(s[i + 1]) || (s.size() > 3 && ((s[i + 1] >= 'a' && s[i + 1] <= 'f') ||
                                                       (s[i + 1] >= 'A' && s[i + 1] <= 'F'))))) {
            continue;
        }
        if (s[i] == '_') {
            return std::nullopt; // Go: an underscore not between digits
        }
        text.push_back(s[i]);
    }
    char *end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || end != text.c_str() + text.size()) {
        return std::nullopt;
    }
    return v;
}

// ------------------------------------------------------------ file helpers

/// os.ReadFile: the text, or nullopt for a failure (an embedded NUL is
/// EINVAL, as Go's returns, and nothing is opened).
std::optional<std::string> read_file(std::string_view path) {
    if (io_error_is_go_invalid(path)) {
        return std::nullopt;
    }
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return std::nullopt;
    }
    return std::move(*data);
}

/// filepath.Join(CG, NAME) for the cgroup paths the sampler joins: the landed
/// join_path (path_util) inserts its own separator and keeps both parts as
/// given, so "/sys/fs/cgroup" + "/a" would be "/sys/fs/cgroup//a" (the same
/// file, but the status view shows it). Go's Join cleans that to
/// "/sys/fs/cgroup/a": the separators at CG's end and NAME's start are trimmed
/// first. CG "/" keeps its root ("/" + "a" is "/a"), and a NAME that is
/// nothing but "." (Go's Join of "/a", "/") is CG itself.
std::string cg_path(std::string_view cg, std::string_view name) {
    while (cg.size() > 1 && cg.back() == '/') {
        cg.remove_suffix(1);
    }
    while (!name.empty() && name.front() == '/') {
        name.remove_prefix(1);
    }
    if (cg == "/") {
        return name.empty() ? std::string("/") : "/" + std::string(name);
    }
    if (name.empty() || name == ".") {
        return std::string(cg);
    }
    return join_path(cg, name);
}

} // namespace

bool io_error_is_go_invalid(std::string_view path) { return path.find('\0') != std::string_view::npos; }

std::vector<std::string> engine_paths(const std::string &root, const std::string &state,
                                      const std::string &projects,
                                      const std::vector<std::string> &project_file_paths) {
    std::vector<std::string> paths{root, state};
    if (!projects.empty()) {
        paths.push_back(projects);
    }
    for (const std::string &p : project_file_paths) {
        if (!p.empty()) {
            paths.push_back(p);
        }
    }
    return paths;
}

uint64_t meminfo(std::string_view key, const EnginePaths &paths) {
    const std::optional<std::string> data = read_file(paths.proc_meminfo);
    if (!data) {
        return 0;
    }
    for (const std::string_view line : split_lines(*data)) {
        const std::vector<std::string_view> f = fields(line);
        if (f.size() >= 2 && f[0].size() == key.size() + 1 && f[0].starts_with(key) && f[0].back() == ':') {
            const std::optional<uint64_t> kb = parse_uint(f[1]);
            return kb ? *kb << 10 : 0;
        }
    }
    return 0;
}

double psi_some_avg10(std::string_view cg, std::string_view resource, const EnginePaths &paths) {
    std::optional<std::string> data;
    if (!cg.empty()) {
        data = read_file(cg_path(cg, std::string(resource) + ".pressure"));
    }
    if (!data) {
        data = read_file(join_path(paths.proc_pressure_dir, resource));
        if (!data) {
            return 0;
        }
    }
    for (const std::string_view line : split_lines(*data)) {
        if (!line.starts_with("some avg10=")) {
            continue;
        }
        const std::vector<std::string_view> f = fields(line.substr(std::string_view("some avg10=").size()));
        // Go indexes Fields(rest)[0] unchecked (a kernel pressure file always
        // has one); an empty rest here reads 0 instead of the panic.
        if (f.empty()) {
            return 0;
        }
        const std::optional<double> v = parse_float(f[0]);
        return v ? *v : 0;
    }
    return 0;
}

std::pair<uint64_t, uint64_t> cgroup_memory(std::string_view cg, const EnginePaths &) {
    if (cg.empty()) {
        return {0, 0};
    }
    uint64_t limit = 0;
    if (const std::optional<std::string> data = read_file(cg_path(cg, "memory.max"))) {
        if (const std::optional<uint64_t> v = parse_uint(trim_go_space(*data))) {
            limit = *v;
        }
    }
    uint64_t current = 0;
    if (const std::optional<std::string> data = read_file(cg_path(cg, "memory.current"))) {
        if (const std::optional<uint64_t> v = parse_uint(trim_go_space(*data))) {
            current = *v;
        }
    }
    return {limit, current};
}

std::string self_cgroup(const EnginePaths &paths) {
    const std::optional<std::string> data = read_file(paths.proc_self_cgroup);
    if (!data) {
        return {};
    }
    for (const std::string_view line : split_lines(*data)) {
        if (line.starts_with("0::")) {
            const std::string_view rest = std::string_view(line).substr(3);
            return cg_path(paths.cgroup_root, rest.empty() ? std::string_view(".") : rest);
        }
    }
    return {};
}

std::pair<int, int> fuse_mounts(const EnginePaths &paths) {
    int limit = 1000;
    if (const std::optional<std::string> data = read_file(paths.fuse_conf)) {
        for (const std::string_view raw : split_lines(*data)) {
            // Go: strings.TrimSpace(strings.SplitN(line, "#", 2)[0]).
            const std::string_view line = trim_go_space(raw.substr(0, raw.find('#')));
            const std::size_t eq = line.find('=');
            if (eq == std::string_view::npos || trim_go_space(line.substr(0, eq)) != "mount_max") {
                continue;
            }
            if (const std::optional<int> n = parse_int(trim_go_space(line.substr(eq + 1)))) {
                limit = *n;
            }
        }
    }
    const std::optional<std::string> data = read_file(paths.proc_self_mountinfo);
    if (!data) {
        return {0, limit};
    }
    int count = 0;
    for (const std::string_view line : split_lines(*data)) {
        const std::size_t sep = line.find(" - ");
        if (sep != std::string_view::npos && line.substr(sep + 3).starts_with("fuse")) {
            ++count;
        }
    }
    return {count, limit};
}

Sampler Sampler::on_this_host() {
    Sampler s;
    s.stat_device = [](std::string_view path) -> std::optional<uint64_t> {
        if (path.empty() || io_error_is_go_invalid(path)) {
            return std::nullopt;
        }
        auto st = ovl::sys::fstatat(AT_FDCWD, path, 0);
        if (!st) {
            return std::nullopt;
        }
        return static_cast<uint64_t>(st->st_dev);
    };
    s.statfs = [](std::string_view path) -> FsView {
        FsView v;
        if (path.empty() || io_error_is_go_invalid(path)) {
            v.error = std::string("statfs ") + std::string(path) + ": " + ovl::sys::stdfs::io_error_text(EINVAL);
            return v;
        }
        auto st = ovl::sys::statfs(path);
        if (!st) {
            v.error = std::string("statfs ") + std::string(path) + ": " + st.error().to_string();
            return v;
        }
        v.size = static_cast<uint64_t>(st->f_blocks) * static_cast<uint64_t>(st->f_bsize);
        v.free = static_cast<uint64_t>(st->f_bavail) * static_cast<uint64_t>(st->f_bsize);
        v.inodes = st->f_files;
        v.free_inodes = st->f_ffree;
        return v;
    };
    s.clock = [] { return sysx::realtime_clock().sec; };
    s.quota = QuotaReads::on_this_host();
    return s;
}

SpaceSample take_space_sample(const std::vector<std::string> &paths, const std::string &root,
                              const QuotaSettings &quota, const std::string &service_cgroup,
                              const Sampler &sampler) {
    SpaceSample s;
    s.at = utc_rfc3339(sampler.clock());
    for (const std::string &path : paths) {
        const std::optional<uint64_t> dev = sampler.stat_device(path);
        if (!dev) {
            continue;
        }
        const auto same = [&](const FsView &v) { return v.dev == *dev; };
        const auto found = std::find_if(s.filesystems.begin(), s.filesystems.end(), same);
        if (found != s.filesystems.end()) {
            found->paths.push_back(path);
            continue;
        }
        FsView v = sampler.statfs(path);
        v.dev = *dev;
        v.paths = {path};
        if (path == root) {
            // The service's user quota on the store (measure: B9 fails closed).
            const QuotaObservation h = measure_quota(quota, root, sampler.quota);
            if (!h.error.empty()) {
                v.error = h.error;
            } else if (h.checked) {
                v.quota = true;
                v.quota_limit = h.limit;
                v.quota_used = h.used;
                v.free = h.available;
            }
        }
        s.filesystems.push_back(std::move(v));
    }
    std::string cg = service_cgroup;
    if (cg.empty()) {
        cg = self_cgroup(sampler.paths);
    }
    s.mem_headroom = meminfo("MemAvailable", sampler.paths);
    s.mem_source = "MemAvailable";
    s.mem_size = meminfo("MemTotal", sampler.paths);
    if (s.mem_headroom == 0) {
        s.mem_source.clear();
    }
    std::tie(s.daemon_mem_max, s.daemon_mem_current) = cgroup_memory(self_cgroup(sampler.paths), sampler.paths);
    s.psi_mem = psi_some_avg10(cg, "memory", sampler.paths);
    s.psi_cpu = psi_some_avg10(cg, "cpu", sampler.paths);
    const uint64_t swap_total = meminfo("SwapTotal", sampler.paths);
    s.swap_used = swap_total - std::min(swap_total, meminfo("SwapFree", sampler.paths));
    if (!io_error_is_go_invalid(sampler.paths.proc_self_fd)) {
        if (DIR *fd = ::opendir(sampler.paths.proc_self_fd.c_str())) {
            int n = 0;
            while (::readdir(fd) != nullptr) {
                ++n;
            }
            ::closedir(fd);
            s.fds = n;
        }
    }
    if (!cg.empty()) {
        if (const std::optional<std::string> data = read_file(cg_path(cg, "pids.current"))) {
            if (const std::optional<int> n = parse_int(trim_go_space(*data))) {
                s.procs = *n;
            }
        }
    }
    std::tie(s.fuse_mounts, s.fuse_mount_max) = fuse_mounts(sampler.paths);
    return s;
}

} // namespace ws
