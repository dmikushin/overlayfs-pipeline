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
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <cstring>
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

/// <linux/dirent.h>'s linux_dirent64 as getdents64 writes it into a buffer.
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[1]; // the name follows NUL-terminated and padded to d_reclen
};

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
/// strconv.Atoi(S) on a 64-bit platform: an optional sign and decimal digits,
/// within int's (int64's) range; nullopt on error. Measured on this host
/// 2026-12-16: "3000000000" is 3000000000 and "9223372036854775808" is out of
/// range -- a 32-bit reader would refuse the first.
std::optional<int64_t> parse_int(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    const bool neg = s.front() == '-';
    const std::string_view digits = (neg || s.front() == '+') ? s.substr(1) : s;
    const std::optional<uint64_t> mag = parse_uint(digits);
    if (!mag) {
        return std::nullopt;
    }
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (neg) {
        if (*mag > kMax + 1) {
            return std::nullopt;
        }
        return *mag == kMax + 1 ? std::numeric_limits<int64_t>::min()
                                : -static_cast<int64_t>(*mag);
    }
    if (*mag > kMax) {
        return std::nullopt;
    }
    return static_cast<int64_t>(*mag);
}

bool is_hex_digit(char c) {
    return is_decimal(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/// One run of digits as Go's ParseFloat reads it: DIGIT ("_" DIGIT)*, an
/// underscore only between two digits, or, when AFTER_DIGIT (the run begins a
/// hexadecimal mantissa), before the first. TEXT receives the digits without
/// the separators. A run that ends in "_" leaves I on that underscore and
/// reports false, so the caller's syntax check sees it.
bool take_digits(std::string_view s, std::size_t &i, bool (*is_digit)(char), std::string &text,
                 bool after_digit) {
    std::size_t n = 0;
    while (i < s.size()) {
        // An underscore is allowed only after a digit (HAS_DIGIT: one of
        // this run, or AFTER_DIGIT for a run Go lets start with "_"), and
        // only in front of a digit that is not at the run's end. Measured
        // 2026-12-16: "0x_1p0" is 1, "0x__1p0", "1e_3", "1_.5" and ".5_" are
        // errors.
        if (s[i] == '_' && (n > 0 || after_digit) && i + 1 < s.size() && is_digit(s[i + 1])) {
            ++i;
            continue;
        }
        if (!is_digit(s[i])) {
            break;
        }
        text.push_back(s[i++]);
        ++n;
    }
    return n > 0;
}

/// strconv.ParseFloat(S, 64) as Go 1.27 reads it, measured on this host
/// 2026-12-14 and 2026-12-16 (tests/testdata/space-sample/go-numbers.out and
/// go-w9c.out): "0x1p-2" is 0.25, "0x10" and "1_e3" are errors, "0x_1p0" is 1,
/// "1_000.5" is 1000.5, "infinity" is +Inf, and "1,5", "1e" and "0.00avg60"
/// are errors. Go's syntax, which strtod only partly shares: '_' separates
/// two digits of the mantissa, or, in a hexadecimal number, two hexadecimal
/// digits -- not an exponent's. A hexadecimal number is "0x" digits [. digits]
/// with a REQUIRED p exponent ("0x10" is a hexadecimal integer to Go, and
/// ParseFloat refuses it); a decimal one is [digits] [. digits] [e [sign]
/// digits]. The text handed to strtod has the separators removed.
std::optional<double> parse_float(std::string_view s) {
    std::string text;
    text.reserve(s.size());
    std::size_t i = 0;
    const std::size_t signed_at = i;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
        text.push_back(s[i++]);
    }
    const bool hex_prefix = s.substr(i, 2) == "0x" || s.substr(i, 2) == "0X";
    // "0x" starts a hexadecimal number in front of a hexadecimal digit, a
    // '_' or a '.'; Go then decides the rest (0x_1p0 is 1, 0x.p1 an error).
    if (hex_prefix && i + 2 < s.size() && (is_hex_digit(s[i + 2]) || s[i + 2] == '_' || s[i + 2] == '.')) {
        text.append(s.substr(i, 2));
        i += 2;
        const std::size_t start = i;
        take_digits(s, i, &is_hex_digit, text, true);
        if (i < s.size() && s[i] == '.') {
            text.push_back(s[i++]);
            take_digits(s, i, &is_hex_digit, text, false);
        }
        if (i == start || (i < s.size() && s[i] == '_')) {
            return std::nullopt; // no digit, or a run ending in '_'
        }
        if (i >= s.size() || (s[i] != 'p' && s[i] != 'P')) {
            return std::nullopt; // Go: a hexadecimal mantissa needs its p
        }
        text.push_back(s[i++]);
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
            text.push_back(s[i++]);
        }
        const std::size_t exp_start = i;
        take_digits(s, i, &is_decimal, text, false);
        if (i == exp_start) {
            return std::nullopt;
        }
    } else {
        const std::size_t start = i;
        take_digits(s, i, &is_decimal, text, false);
        const bool whole = i > start;
        bool frac = false;
        if (i < s.size() && s[i] == '.') {
            text.push_back(s[i++]);
            const std::size_t frac_start = i;
            take_digits(s, i, &is_decimal, text, false);
            frac = i > frac_start;
        }
        if (i < s.size() && s[i] == '_') {
            return std::nullopt; // "1_", "1._5" or "1.5_"
        }
        if (!whole && !frac) {
            // No digits: Go's special() reads the rest as a letter name, with
            // the sign in front of it (START is past the sign).
            std::string lower;
            for (const char c : s.substr(signed_at)) {
                lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
            }
            // A sign may precede inf/infinity but never nan, as measured
            // 2026-12-16 ("-inf" is -Inf, "-nan" an error); a digit run
            // followed by a letter is not a number ("12x"), and neither is a
            // lone '.'.
            const bool signed_name = !lower.empty() && (lower.front() == '+' || lower.front() == '-');
            if (signed_name) {
                lower.erase(0, 1);
            } else if (i > start) {
                return std::nullopt;
            }
            if (lower == "inf" || lower == "infinity") {
                text += "inf";
            } else if (lower == "nan" && !signed_name) {
                text += "nan";
            } else {
                return std::nullopt;
            }
            return std::strtod(text.c_str(), nullptr);
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            text.push_back(s[i++]);
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
                text.push_back(s[i++]);
            }
            const std::size_t exp_start = i;
            take_digits(s, i, &is_decimal, text, false);
            if (i == exp_start) {
                return std::nullopt;
            }
        }
    }
    if (i != s.size()) {
        return std::nullopt;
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

/// Go's len(os.ReadDir(FD_DIR)): the directory's entries without "." and
/// "..". Go opens the directory, reads it with getdents64, and counts every
/// entry it finds; the directory's own descriptor is among them (validated
/// 2026-12-16: Go counted 7 while the same process's fd table showed fds
/// 0..5 and the directory's fd 6). ::readdir is not used because libc reports
/// "." and ".." and re-enters the listing on some descriptors: a raw
/// getdents64 loop counts exactly what the kernel returned. -1 (Go's
/// s.FDs stays 0) when the directory cannot be opened or a read fails.
int64_t count_open_fds(std::string_view dir_path) {
    if (dir_path.empty() || io_error_is_go_invalid(dir_path)) {
        return -1;
    }
    const int fd = ::open(std::string(dir_path).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    int64_t n = 0;
    std::vector<char> buf(16384);
    while (true) {
        const long got = ::syscall(SYS_getdents64, fd, buf.data(), buf.size());
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return -1;
        }
        if (got == 0) {
            break;
        }
        for (long off = 0; off < got;) {
            linux_dirent64 entry;
            std::memcpy(&entry, buf.data() + off, offsetof(linux_dirent64, d_name));
            const char *const d_name = buf.data() + off + offsetof(linux_dirent64, d_name);
            // The name is NUL-terminated inside the record; Go's DirEntry
            // names are exactly the bytes before that NUL.
            const std::string_view name(d_name, ::strnlen(d_name, entry.d_reclen - offsetof(linux_dirent64, d_name)));
            if (name != "." && name != "..") {
                ++n;
            }
            off += entry.d_reclen;
        }
    }
    ::close(fd);
    return n;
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
    // Go reads filepath.Join(cg, resource+".pressure") and then throws that
    // reading away whenever cg is empty: `if cg == "" || err != nil` replaces
    // it with the host's file. Measured 2026-12-16 with memory.pressure in the
    // cwd (7.77) and the host's 0.00 for memory: Go returned 0, and a
    // memory.pressure under a relative cgroup "svc" was read (7.77). So only a
    // non-empty CG reaches a cgroup file here, and an empty one goes straight
    // to the host's, which is what Go computes.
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

std::pair<int64_t, int64_t> fuse_mounts(const EnginePaths &paths) {
    int64_t limit = 1000;
    if (const std::optional<std::string> data = read_file(paths.fuse_conf)) {
        for (const std::string_view raw : split_lines(*data)) {
            // Go: strings.TrimSpace(strings.SplitN(line, "#", 2)[0]).
            const std::string_view line = trim_go_space(raw.substr(0, raw.find('#')));
            const std::size_t eq = line.find('=');
            if (eq == std::string_view::npos || trim_go_space(line.substr(0, eq)) != "mount_max") {
                continue;
            }
            if (const std::optional<int64_t> n = parse_int(trim_go_space(line.substr(eq + 1)))) {
                limit = *n;
            }
        }
    }
    const std::optional<std::string> data = read_file(paths.proc_self_mountinfo);
    if (!data) {
        return {0, limit};
    }
    int64_t count = 0;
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
        // Go's "statfs %s: %v" of unix.Statfs's errno: the bare errno text,
        // lowercase, with no "(os error N)" (measured on this host 2026-12-16:
        // "statfs /no-such-path-w9c: no such file or directory"). glibc's
        // strerror capitalises the first letter ("No such file or directory")
        // and Go's errno.Error() does not, so that letter is folded. An empty
        // or NUL-bearing path reaches no syscall, and Go's unix.Statfs's own
        // EINVAL text is what %v would print there.
        const auto failure = [&](int errno_value) {
            std::string text = std::strerror(errno_value);
            if (!text.empty() && text.front() >= 'A' && text.front() <= 'Z') {
                text.front() = static_cast<char>(text.front() - 'A' + 'a');
            }
            v.error = std::string("statfs ") + std::string(path) + ": " + text;
        };
        if (path.empty() || io_error_is_go_invalid(path)) {
            failure(EINVAL);
            return v;
        }
        auto st = ovl::sys::statfs(path);
        if (!st) {
            failure(st.error().err);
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
            // v.free is the statfs reading, Go's FsAvail for this filesystem.
            const QuotaObservation h = measure_quota(quota, root, v.free, sampler.quota);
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
    // An empty CG reaches psi_some_avg10 as "" (Go's filepath.Join turns it
    // into the bare resource name, read relative to the cwd first).
    s.psi_mem = psi_some_avg10(cg, "memory", sampler.paths);
    s.psi_cpu = psi_some_avg10(cg, "cpu", sampler.paths);
    const uint64_t swap_total = meminfo("SwapTotal", sampler.paths);
    s.swap_used = swap_total - std::min(swap_total, meminfo("SwapFree", sampler.paths));
    s.fds = std::max<int64_t>(0, count_open_fds(sampler.paths.proc_self_fd));
    if (!cg.empty()) {
        if (const std::optional<std::string> data = read_file(cg_path(cg, "pids.current"))) {
            if (const std::optional<int64_t> n = parse_int(trim_go_space(*data))) {
                s.procs = *n;
            }
        }
    }
    std::tie(s.fuse_mounts, s.fuse_mount_max) = fuse_mounts(sampler.paths);
    return s;
}

} // namespace ws
