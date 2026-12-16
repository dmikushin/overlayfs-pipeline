// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/tar_writer.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <limits>

namespace ws {
namespace {

constexpr std::size_t kBlock = 512;

bool ascii(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c != 0 && c < 0x80; });
}

std::string strip_non_ascii(std::string_view name) {
    std::string clean;
    for (unsigned char c : name) if (c != 0 && c < 0x80) clean.push_back(static_cast<char>(c));
    return clean;
}

// writePAXHeader + writeRawFile: path.Join(path.Dir(name), "PaxHeaders.0",
// path.Base(name)), toASCII, truncate to 100, trim trailing slashes.
std::string pax_header_name(std::string_view name) {
    std::string clean = strip_non_ascii(name);
    std::string joined;
    if (!name.empty() && name.back() == '/') {
        joined = clean + "PaxHeaders.0";
    } else {
        const std::size_t slash = clean.find_last_of('/');
        joined = (slash == std::string::npos ? "" : clean.substr(0, slash + 1)) + "PaxHeaders.0/" +
                 clean.substr(slash == std::string::npos ? 0 : slash + 1);
    }
    if (joined.size() > 100) joined.resize(100);
    while (!joined.empty() && joined.back() == '/') joined.pop_back();
    return joined;
}

bool fits_octal(std::size_t n, std::int64_t value) {
    return value >= 0 && (n >= 22 || value < (std::int64_t{1} << ((n - 1) * 3)));
}

std::string octal(std::size_t n, std::int64_t value) {
    std::string out(n - 1, '0');
    out.push_back('\0');
    std::string digits;
    do {
        digits.insert(digits.begin(), static_cast<char>('0' + value % 8));
        value /= 8;
    } while (value != 0);
    out.replace(n - 1 - digits.size(), digits.size(), digits);
    return out;
}

bool split_ustar(std::string_view name, std::string &prefix, std::string &suffix) {
    std::size_t length = name.size();
    if (length <= 100 || !ascii(name)) return false;
    if (length > 156) length = 156;
    else if (name[length - 1] == '/') --length;
    const std::size_t slash = name.substr(0, length).find_last_of('/');
    if (slash == std::string_view::npos || slash == 0 || name.size() - slash - 1 > 100 || slash > 155) return false;
    prefix = std::string(name.substr(0, slash));
    suffix = std::string(name.substr(slash + 1));
    return true;
}

// archive/tar formatter.formatString: copy, NUL-terminate, and for an
// overflowing name replace a trailing slash at the field's end with a NUL.
void format_string_field(std::array<char, kBlock> &header, std::size_t at, std::size_t size, std::string_view value) {
    const std::size_t n = std::min(size, value.size());
    std::copy_n(value.data(), n, header.data() + at);
    if (value.size() <= size) return;
    if (header[at + size - 1] != '/') return;
    std::size_t trim = size - 1;
    while (trim > 0 && value[trim - 1] == '/') --trim;
    header[at + trim] = 0;
}

void field(std::array<char, kBlock> &header, std::size_t at, std::size_t size, std::string_view value) {
    const std::size_t n = std::min(size, value.size());
    std::copy_n(value.data(), n, header.data() + at);
}

void checksum(std::array<char, kBlock> &header) {
    std::fill(header.begin() + 148, header.begin() + 156, ' ');
    std::int64_t sum = 0;
    for (unsigned char c : header) sum += c;
    const std::string value = octal(7, sum);
    field(header, 148, 7, value);
    header[155] = ' ';
}

std::expected<std::string, IoError> pax_record(std::string_view key, std::string_view value) {
    if (key.empty() || key.find('=') != std::string_view::npos || key.find('\0') != std::string_view::npos ||
        value.find('\0') != std::string_view::npos) {
        return std::unexpected(IoError{EINVAL, "tar: invalid PAX record"});
    }
    std::size_t n = key.size() + value.size() + 3;
    n += std::to_string(n).size();
    std::string out = std::to_string(n) + " " + std::string(key) + "=" + std::string(value) + "\n";
    if (out.size() != n) out = std::to_string(out.size()) + " " + std::string(key) + "=" + std::string(value) + "\n";
    return out;
}

// archive/tar formatPAXTime.
std::string pax_time(std::int64_t secs, std::int64_t nsecs) {
    if (nsecs == 0) return std::to_string(secs);
    std::string sign;
    if (secs < 0) {
        sign = "-";
        secs = -(secs + 1);
        nsecs = -(nsecs - 1000000000);
    }
    char frac[16];
    std::snprintf(frac, sizeof frac, "%09lld", static_cast<long long>(nsecs));
    std::string out = sign + std::to_string(secs) + "." + frac;
    while (!out.empty() && out.back() == '0') out.pop_back();
    return out;
}

std::expected<void, IoError> append_header_block(std::string &out, std::string_view name, std::string_view linkname,
                                                 char typeflag, std::int64_t mode, std::int64_t uid,
                                                 std::int64_t gid, std::int64_t size, std::int64_t mtime,
                                                 bool raw_pax, bool split_name) {
    if (!fits_octal(8, mode) || !fits_octal(8, uid) || !fits_octal(8, gid) || !fits_octal(12, size) ||
        !fits_octal(12, mtime)) return std::unexpected(IoError{EINVAL, "tar: field too long"});
    std::array<char, kBlock> header{};
    std::string view(name);
    std::string prefix;
    std::string suffix;
    if (split_name && split_ustar(view, prefix, suffix)) view = std::move(suffix);
    format_string_field(header, 0, 100, view);
    field(header, 100, 8, octal(8, mode));
    field(header, 108, 8, octal(8, uid));
    field(header, 116, 8, octal(8, gid));
    field(header, 124, 12, octal(12, size));
    field(header, 136, 12, octal(12, mtime));
    header[156] = typeflag;
    format_string_field(header, 157, 100, linkname);
    field(header, 257, 6, "ustar\000");
    field(header, 263, 2, "00");
    if (!raw_pax) {
        field(header, 329, 8, octal(8, 0));
        field(header, 337, 8, octal(8, 0));
        if (split_name) field(header, 345, 155, prefix);
    }
    checksum(header);
    out.append(header.data(), header.size());
    return {};
}

std::string pad_for(std::int64_t size) {
    const std::size_t rem = static_cast<std::size_t>(size % 512);
    return std::string(rem == 0 ? 0 : 512 - rem, '\0');
}

} // namespace

std::expected<std::string, IoError> tar_entry_headers(const TarWriteEntry &entry, std::int64_t body_size) {
    if (entry.name.empty() || body_size < 0) {
        return std::unexpected(IoError{EINVAL, "tar: invalid entry"});
    }
    if ((entry.typeflag == '0' || entry.typeflag == '3' || entry.typeflag == '4' || entry.typeflag == '6') &&
        entry.name.back() == '/') {
        return std::unexpected(IoError{EINVAL, "archive/tar: cannot encode header: filename may not have trailing slash"});
    }
    std::string out;
    std::map<std::string, std::string> pax = entry.pax;
    std::string ustar_prefix, ustar_suffix;
    const bool name_splittable = ascii(entry.name) && split_ustar(entry.name, ustar_prefix, ustar_suffix);
    const bool long_or_non_ascii_name = !ascii(entry.name) || entry.name.size() > 100;
    // archive/tar allowedFormats: a path/linkpath PAX record is produced for
    // any name that does not fit plain USTAR (non-ASCII or > 100 bytes), even
    // when it could be split: PAX is then chosen only if something else (e.g.
    // sub-second mtime, preferPAX) rules USTAR out. With Format=FormatPAX
    // (workspace_overlay.go ~129) USTAR stays allowed unless such a field is
    // present.
    if (long_or_non_ascii_name && pax.find("path") == pax.end()) pax["path"] = entry.name;
    if (!entry.linkname.empty() && (!ascii(entry.linkname) || entry.linkname.size() > 100) &&
        pax.find("linkpath") == pax.end()) pax["linkpath"] = entry.linkname;
    if (!fits_octal(8, entry.uid)) pax["uid"] = std::to_string(entry.uid);
    if (!fits_octal(8, entry.gid)) pax["gid"] = std::to_string(entry.gid);
    if (!fits_octal(12, body_size)) pax["size"] = std::to_string(body_size);
    if ((!fits_octal(12, entry.mtime) || entry.mtime_nsec != 0) && pax.find("mtime") == pax.end()) {
        pax["mtime"] = pax_time(entry.mtime, entry.mtime_nsec);
    }
    const bool ustar_ok = ascii(entry.name) && (entry.name.size() <= 100 || name_splittable) &&
                          ascii(entry.linkname) && entry.linkname.size() <= 100 && fits_octal(8, entry.uid) &&
                          fits_octal(8, entry.gid) && fits_octal(12, body_size) && fits_octal(12, entry.mtime) &&
                          entry.mtime_nsec == 0 && entry.pax.empty() && pax.find("mtime") == pax.end();
    // USTAR selected: writeUSTARHeader ignores the collected PAX records.
    if (ustar_ok) pax.clear();
    if (!pax.empty()) {
        std::string records;
        for (const auto &[key, value] : pax) {
            auto record = pax_record(key, value);
            if (!record) return std::unexpected(record.error());
            records += *record;
        }
        const std::string pax_name = pax_header_name(entry.name);
        if (auto wrote = append_header_block(out, pax_name, "", 'x', 0, 0, 0,
                                             static_cast<std::int64_t>(records.size()), 0, true, false); !wrote)
            return std::unexpected(wrote.error());
        out.append(records);
        out.append(pad_for(static_cast<std::int64_t>(records.size())));
    }
    const std::string header_name = pax.empty() ? entry.name : strip_non_ascii(entry.name);
    const std::string header_link = pax.empty() ? entry.linkname : strip_non_ascii(entry.linkname);
    const std::int64_t header_uid = fits_octal(8, entry.uid) ? entry.uid : 0;
    const std::int64_t header_gid = fits_octal(8, entry.gid) ? entry.gid : 0;
    const std::int64_t header_size = fits_octal(12, body_size) ? body_size : 0;
    const std::int64_t header_mtime = fits_octal(12, entry.mtime) ? entry.mtime : 0;
    if (auto wrote = append_header_block(out, header_name, header_link, entry.typeflag, entry.mode, header_uid,
                                         header_gid, header_size, header_mtime, false, pax.empty()); !wrote)
        return std::unexpected(wrote.error());
    return out;
}

std::expected<std::string, IoError> tar_write(const std::vector<TarWriteEntry> &entries) {
    std::string out;
    for (const TarWriteEntry &entry : entries) {
        if (entry.body.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
            return std::unexpected(IoError{EINVAL, "tar: invalid entry"});
        }
        auto headers = tar_entry_headers(entry, static_cast<std::int64_t>(entry.body.size()));
        if (!headers) return std::unexpected(headers.error());
        out += *headers;
        out.append(entry.body);
        out.append(pad_for(static_cast<std::int64_t>(entry.body.size())));
    }
    tar_write_trailer(out);
    return out;
}

void tar_write_trailer(std::string &out) {
    out.append(1024, '\0');
}

} // namespace ws
