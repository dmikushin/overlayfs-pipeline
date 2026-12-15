// SPDX-License-Identifier: GPL-2.0-or-later
//
// The user-quota measure (see quota.hpp). Every function keeps Go's steps of
// internal/engine/space.go and durable.go:quotaState in order, and its
// sentences are Go's, byte for byte.

#include "core/quota.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <optional>
#include <string>
#include <vector>

#include "core/store_loss.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// ------------------------------------------------------------ Go's strings

/// unicode.IsSpace of the ASCII range: the mount options and ids this file
/// splits are kernel text. A byte at or above 0x80 is not a separator (Go's
/// White_Space set has no character below U+0085 outside ASCII).
bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/// strings.Fields for ASCII text.
std::vector<std::string_view> fields(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_ascii_space(s[i])) {
            ++i;
        }
        const std::size_t start = i;
        while (i < s.size() && !is_ascii_space(s[i])) {
            ++i;
        }
        if (i > start) {
            out.push_back(s.substr(start, i - start));
        }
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

/// strings.Split(OPTIONS, ",").
std::vector<std::string_view> split_commas(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t comma = s.find(',', start);
        if (comma == std::string_view::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, comma - start));
        start = comma + 1;
    }
}

/// strconv.FormatUint(V, 10) as the mount id a mountinfo line names.
std::string format_u64(uint64_t v) { return std::to_string(v); }

/// strconv.FormatFloat(V, 'f', -1, 64): the shortest decimal that reads back
/// as V, never in exponent form ('f'). Every call here is V / 2^30 of a
/// 64-bit limit, a dyadic number, and for those Go's shortest form and C++'s
/// are the same digits.
std::string format_float_f(double v) {
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::fixed);
    return std::string(buf, r.ptr);
}

/// Go's fmt of a uint64 with %d or %x.
std::string hex_lower(uint32_t v) {
    char buf[16];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, 16);
    return std::string(buf, r.ptr);
}

/// os.ReadFile on a path read from /proc: nullopt is Go's error (an embedded
/// NUL is EINVAL there, and nothing is opened).
std::optional<std::string> read_file(std::string_view path) {
    if (path.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return std::nullopt;
    }
    return std::move(*data);
}

/// os.ReadFile for os.Open's error text ("open PATH: ERR (os error N)").
std::expected<std::string, int> open_read(std::string_view path) {
    if (path.find('\0') != std::string_view::npos) {
        return std::unexpected(EINVAL);
    }
    return ovl::sys::stdfs::read_to_string(path);
}

} // namespace

std::string go_error_text(std::string_view what, int errno_value) {
    return std::string(what) + ": " + ovl::sys::stdfs::io_error_text(errno_value);
}

std::expected<bool, std::string> quota_in_mountinfo(std::string_view data, std::string_view id) {
    for (const std::string_view line : split_lines(data)) {
        const std::vector<std::string_view> f = fields(line);
        if (f.size() < 10 || f[0] != id) {
            continue;
        }
        // slices.Index(fields[6:], "-")
        std::size_t sep = f.size();
        for (std::size_t k = 6; k < f.size(); ++k) {
            if (f[k] == "-") {
                sep = k;
                break;
            }
        }
        if (sep == f.size() || sep + 3 >= f.size()) {
            return std::unexpected("malformed mountinfo line for mount id " + std::string(id) + ": \"" +
                                   std::string(line) + "\"");
        }
        const std::string options = std::string(f[5]) + "," + std::string(f[sep + 3]);
        for (const std::string_view opt : split_commas(options)) {
            if (opt == "usrquota" || opt == "quota" || opt.starts_with("usrjquota=")) {
                return true;
            }
        }
        return false;
    }
    return std::unexpected("mount id " + std::string(id) + " not found in /proc/self/mountinfo");
}

std::expected<bool, std::string> mount_has_quota(std::string_view path, std::string_view mountinfo,
                                                 const QuotaReads &) {
    // unix.Statx(AT_FDCWD, path, 0, STATX_MNT_ID, &stx): follows a symlink.
    auto stx = ovl::sys::statx(AT_FDCWD, path, 0, STATX_MNT_ID);
    if (!stx) {
        return std::unexpected(go_error_text("statx " + std::string(path), stx.error().err));
    }
    const std::expected<std::string, int> data = open_read(mountinfo);
    if (!data) {
        return std::unexpected(go_error_text("open " + std::string(mountinfo), data.error()));
    }
    return quota_in_mountinfo(*data, format_u64(stx->stx_mnt_id));
}

std::expected<std::pair<uint64_t, uint64_t>, std::string> interpret_quota(const IfDqblk &q) {
    if ((q.valid & (kQifBLimits | kQifSpace)) != (kQifBLimits | kQifSpace)) {
        return std::unexpected("quotactl_fd: reply lacks block limits or space (valid=" +
                               hex_lower(q.valid) + ")");
    }
    if (q.b_hard_limit == 0 && q.b_soft_limit == 0 && q.cur_space == 0) {
        return std::unexpected(
            "quotactl_fd: reply has no limits and no accounted space; quota accounting is not active on "
            "this filesystem");
    }
    uint64_t limit = q.b_hard_limit;
    if (q.b_soft_limit != 0 && (limit == 0 || q.b_soft_limit < limit)) {
        limit = q.b_soft_limit;
    }
    return std::make_pair(limit * 1024, q.cur_space);
}

uint64_t quota_available(uint64_t limit, uint64_t used) { return limit > used ? limit - used : 0; }

uint64_t go_headroom(bool checked, uint64_t f_bavail, uint64_t limit, uint64_t used) {
    uint64_t avail = f_bavail;
    if (checked && limit != 0) {
        avail = std::min(avail, quota_available(limit, used));
    }
    return avail;
}

QuotaObservation measure_quota(const QuotaSettings &cfg, const std::string &root, uint64_t f_bavail,
                               const QuotaReads &reads) {
    QuotaObservation h;
    bool check = cfg.user_quota == "required";
    if (cfg.user_quota == "auto") {
        // boundedFS("read mount options of "+root, ..., mountHasQuota)
        auto enabled = reads.mount_has_quota(root);
        if (!enabled) {
            h.error = "space check: inspect mount options of " + root + ": " + enabled.error();
            return h;
        }
        check = *enabled;
    }
    if (!check) {
        return h;
    }
    // boundedFS("read user quota on "+root, ..., userQuota)
    auto q = reads.user_quota(root);
    const uint64_t uid = reads.uid();
    if (!q) {
        h.error = "space check: read user quota of uid " + format_u64(uid) + " on " + root +
                  " (user_quota=" + cfg.user_quota + "): " + q.error();
        return h;
    }
    const auto [limit, used] = *q;
    if (limit == 0 && cfg.quota_bytes > 0) {
        // B9: the configured quota is gone (a tmpfs quota does not survive a
        // reboot); "no limit" is not read as unlimited.
        h.error = "space check: the user quota of uid " + format_u64(uid) + " on " + root +
                  " reads no limit, but quota_bytes=" + format_u64(cfg.quota_bytes) +
                  " is configured (a tmpfs quota is lost at reboot): restart the unit, which re-applies "
                  "it with setquota";
        h.refusal = true;
        return h;
    }
    h.checked = true;
    h.limit = limit;
    h.used = used;
    h.available = go_headroom(true, f_bavail, limit, used);
    return h;
}

std::string quota_state(std::string_view root, const QuotaReads &reads) {
    // mountTarget: the mountpoint of the mount id statx names.
    auto stx = ovl::sys::statx(AT_FDCWD, root, 0, STATX_MNT_ID);
    std::string target;
    if (!stx) {
        return "unknown, the mount of " + std::string(root) + " cannot be read: " + stx.error().to_string();
    }
    bool found = false;
    if (const std::optional<std::string> data = read_file("/proc/self/mountinfo")) {
        const std::string id = format_u64(stx->stx_mnt_id);
        for (const std::string_view line : split_lines(*data)) {
            const std::vector<std::string_view> f = fields(line);
            if (f.size() > 4 && f[0] == id) {
                target = std::string(f[4]);
                found = true;
                break;
            }
        }
    }
    if (!found) {
        return "unknown, the mount of " + std::string(root) + " cannot be read: " +
               ("mount id " + format_u64(stx->stx_mnt_id) + " not found in /proc/self/mountinfo");
    }
    // Go passes the mount target's path here; mountHasQuota resolves the same
    // mount id either way.
    auto enabled = reads.mount_has_quota(target);
    if (!enabled) {
        return "unknown, the mount options of " + target + " cannot be read: " + enabled.error();
    }
    if (!*enabled) {
        return "not enforced, " + target + " has no usrquota";
    }
    auto q = reads.user_quota(root);
    if (!q) {
        return "unknown, the user quota on " + target + " cannot be read: " + q.error();
    }
    const uint64_t limit = q->first;
    if (limit == 0) {
        return "not enforced, no limit for uid " + format_u64(reads.uid()) + " on " + target +
               " (the unit applies it with setquota at start)";
    }
    return format_float_f(static_cast<double>(limit) / static_cast<double>(uint64_t{1} << 30)) + " GiB";
}

namespace {

std::string slog_time() {
    const sysx::Realtime now = sysx::realtime_clock();
    const sysx::LocalTime local = sysx::local_time(now.sec);
    if (!local.ok) {
        return utc_rfc3339(now.sec);
    }
    const int offset = local.offset_seconds;
    const char sign = offset < 0 ? '-' : '+';
    const int absolute = offset < 0 ? -offset : offset;
    char text[64];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02d:%02d", local.year, local.month,
                  local.day, local.hour, local.minute, local.second, now.nsec / 1000000, sign, absolute / 3600,
                  (absolute / 60) % 60);
    return text;
}

std::string quote_text(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char c : text) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::expected<std::string, std::string> fstab_with_quota(std::string_view path) {
    auto stx = ovl::sys::statx(AT_FDCWD, path, 0, STATX_MNT_ID);
    if (!stx) {
        return std::unexpected(ovl::sys::stdfs::io_error_text(stx.error().err));
    }
    const std::expected<std::string, int> data = open_read("/proc/self/mountinfo");
    if (!data) {
        return std::unexpected(ovl::sys::stdfs::io_error_text(data.error()));
    }
    const std::string id = format_u64(stx->stx_mnt_id);
    for (const std::string_view line : split_lines(*data)) {
        const std::vector<std::string_view> f = fields(line);
        if (f.size() < 10 || f[0] != id) {
            continue;
        }
        std::size_t sep = f.size();
        for (std::size_t i = 6; i < f.size(); ++i) {
            if (f[i] == "-") {
                sep = i;
                break;
            }
        }
        if (sep == f.size() || sep + 3 >= f.size()) {
            return std::unexpected("malformed mountinfo line \"" + std::string(line) + "\"");
        }
        const std::string mount_options = std::string(f[5]) + "," + std::string(f[sep + 3]);
        std::vector<std::string_view> options;
        for (const std::string_view opt : split_commas(mount_options)) {
            if (opt != "" && opt != "rw" && std::find(options.begin(), options.end(), opt) == options.end()) {
                options.push_back(opt);
            }
        }
        options.push_back("usrquota");
        std::string joined;
        for (std::size_t i = 0; i < options.size(); ++i) {
            if (i != 0) {
                joined.push_back(',');
            }
            joined += options[i];
        }
        return std::string(f[sep + 2]) + " " + std::string(f[4]) + " " + std::string(f[sep + 1]) + " " + joined +
               " 0 0";
    }
    return std::unexpected("mount id " + id + " not found in /proc/self/mountinfo");
}

} // namespace

int check_quota_mount_main(const std::vector<std::string> &args) {
    if (args.size() != 1) {
        std::fprintf(stderr, "time=%s level=ERROR msg=%s component=workspaced exit=2\n",
                     slog_time().c_str(), quote_text("check-quota-mount PATH").c_str());
        return 2;
    }
    const std::string &path = args[0];
    const auto enabled = mount_has_quota(path, "/proc/self/mountinfo", QuotaReads{});
    if (!enabled) {
        std::string reason = enabled.error();
        const std::string prefix = "statx " + path + ": ";
        if (reason.starts_with(prefix)) {
            reason.erase(0, prefix.size());
            if (!reason.empty() && reason[0] >= 'A' && reason[0] <= 'Z') {
                reason[0] = static_cast<char>(reason[0] - 'A' + 'a');
            }
            const std::size_t marker = reason.rfind(" (os error ");
            if (marker != std::string::npos) {
                reason.erase(marker);
            }
        }
        std::fprintf(stderr, "time=%s level=ERROR msg=%s component=workspaced exit=1\n",
                     slog_time().c_str(),
                     quote_text("check-quota-mount: read the mount options of " + path + ": " + reason).c_str());
        return 1;
    }
    if (*enabled) {
        return 0;
    }
    const auto line = fstab_with_quota(path);
    if (!line) {
        std::fprintf(stderr, "time=%s level=ERROR msg=%s component=workspaced exit=1\n", slog_time().c_str(),
                     quote_text("check-quota-mount: " + path +
                                " is not mounted with usrquota, and its fstab line cannot be derived: " + line.error())
                         .c_str());
        return 1;
    }
    const std::vector<std::string_view> f = fields(*line);
    const std::string remedy = f.size() > 2 && f[2] == "tmpfs"
                                    ? "tmpfs cannot enable usrquota by a remount (the kernel refuses), so it must be among the options " + path +
                                          " is mounted with: put this line in /etc/fstab (or the option in its mount unit's Options=); it takes effect at its next mount, for /dev/shm the next boot (systemd itself mounts /dev/shm with usrquota when the kernel supports tmpfs quotas)"
                                    : "add this line to /etc/fstab and remount " + path + " (mount -o remount " + path + ")";
    std::fprintf(stderr,
                 "check-quota-mount: %s is not mounted with usrquota, so the service's quota cannot be applied (setquota fails) and every build would be refused with 75; %s:\n%s\n",
                 path.c_str(), remedy.c_str(), line->c_str());
    return 1;
}

QuotaReads QuotaReads::on_this_host() {
    QuotaReads r;
    r.uid = [] { return static_cast<uint32_t>(::getuid()); };
    r.mount_has_quota = [](std::string_view path) -> std::expected<bool, std::string> {
        return ws::mount_has_quota(path, "/proc/self/mountinfo", QuotaReads{});
    };
    r.user_quota = [uid = r.uid](
                       std::string_view path) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        // os.Open(path): read-only, no mode argument.
        auto fd = ovl::sys::stdfs::open(path, O_RDONLY, 0);
        if (!fd) {
            return std::unexpected(go_error_text("open " + std::string(path), fd.error()));
        }
        sysx::Dqblk q;
        const int err = sysx::quotactl_fd_getquota(fd->as_raw_fd(), uid(), q);
        if (err != 0) {
            const std::string text = err == ESRCH ? "quota not enabled (ESRCH)"
                                                  : ovl::sys::stdfs::io_error_text(err);
            return std::unexpected("quotactl_fd: " + text);
        }
        IfDqblk plain;
        plain.b_hard_limit = q.b_hard_limit;
        plain.b_soft_limit = q.b_soft_limit;
        plain.cur_space = q.cur_space;
        plain.i_hard_limit = q.i_hard_limit;
        plain.i_soft_limit = q.i_soft_limit;
        plain.cur_inodes = q.cur_inodes;
        plain.b_time = q.b_time;
        plain.i_time = q.i_time;
        plain.valid = q.valid;
        plain.pad = q.pad;
        return interpret_quota(plain);
    };
    return r;
}

} // namespace ws
