// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/tar_writer.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>

namespace ws {
namespace {

constexpr std::size_t kBlock = 512;

bool ascii(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c < 0x80; });
}

std::string strip_non_ascii(std::string_view name) {
    std::string clean;
    for (unsigned char c : name) if (c < 0x80) clean.push_back(static_cast<char>(c));
    return clean;
}

std::string pax_header_name(std::string_view name) {
    std::string clean = strip_non_ascii(name);
    if (!name.empty() && name.back() == '/') return clean + "PaxHeaders.0";
    const std::size_t slash = clean.find_last_of('/');
    return (slash == std::string::npos ? "" : clean.substr(0, slash + 1)) + "PaxHeaders.0/" +
           clean.substr(slash == std::string::npos ? 0 : slash + 1);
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

std::expected<void, IoError> append_raw(std::string &out, std::string name, std::string_view body, char typeflag,
                                        std::int64_t mode, std::int64_t uid, std::int64_t gid, std::int64_t mtime,
                                        bool raw_pax_header, bool split_name = true) {
    if (!fits_octal(8, mode) || !fits_octal(8, uid) || !fits_octal(8, gid) || !fits_octal(12, static_cast<std::int64_t>(body.size())) ||
        !fits_octal(12, mtime)) return std::unexpected(IoError{EINVAL, "tar: field too long"});
    std::array<char, kBlock> header{};
    std::string prefix;
    std::string suffix;
    if (split_name && split_ustar(name, prefix, suffix)) name = std::move(suffix);
    field(header, 0, 100, name);
    field(header, 100, 8, octal(8, mode));
    field(header, 108, 8, octal(8, uid));
    field(header, 116, 8, octal(8, gid));
    field(header, 124, 12, octal(12, static_cast<std::int64_t>(body.size())));
    field(header, 136, 12, octal(12, mtime));
    header[156] = typeflag;
    field(header, 257, 6, "ustar\000");
    field(header, 263, 2, "00");
    if (!raw_pax_header) {
        field(header, 329, 8, octal(8, 0));
        field(header, 337, 8, octal(8, 0));
        if (split_name) field(header, 345, 155, prefix);
    }
    checksum(header);
    out.append(header.data(), header.size());
    out.append(body);
    out.append((kBlock - body.size() % kBlock) % kBlock, '\0');
    return {};
}

} // namespace

std::expected<std::string, IoError> tar_write(const std::vector<TarWriteEntry> &entries) {
    std::string out;
    for (const TarWriteEntry &entry : entries) {
        if (entry.name.empty() || entry.body.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
            return std::unexpected(IoError{EINVAL, "tar: invalid entry"});
        }
        if (entry.name.size() > 255 && entry.name.back() == '/') {
            return std::unexpected(IoError{EINVAL, "archive/tar: cannot encode header: filename may not have trailing slash"});
        }
        std::map<std::string, std::string> pax = entry.pax;
        std::string ignored_prefix, ignored_suffix;
        if ((!ascii(entry.name) || (entry.name.size() > 100 && !split_ustar(entry.name, ignored_prefix, ignored_suffix))) &&
            pax.find("path") == pax.end()) pax["path"] = entry.name;
        if (!fits_octal(8, entry.uid)) pax["uid"] = std::to_string(entry.uid);
        if (!fits_octal(8, entry.gid)) pax["gid"] = std::to_string(entry.gid);
        if (!fits_octal(12, entry.mtime)) pax["mtime"] = std::to_string(entry.mtime);
        if (entry.pax.size() != 0 || !pax.empty()) {
            std::string records;
            for (const auto &[key, value] : pax) {
                auto record = pax_record(key, value);
                if (!record) return std::unexpected(record.error());
                records += *record;
            }
            if (auto wrote = append_raw(out, pax_header_name(entry.name), records, 'x', 0, 0, 0, 0, true, false); !wrote) return std::unexpected(wrote.error());
        }
        const std::string header_name = ascii(entry.name) ? entry.name : strip_non_ascii(entry.name);
        const std::int64_t header_uid = fits_octal(8, entry.uid) ? entry.uid : 0;
        const std::int64_t header_gid = fits_octal(8, entry.gid) ? entry.gid : 0;
        const std::int64_t header_mtime = fits_octal(12, entry.mtime) ? entry.mtime : 0;
        if (auto wrote = append_raw(out, header_name, entry.body, entry.typeflag, entry.mode, header_uid, header_gid, header_mtime,
                                    false, pax.empty()); !wrote)
            return std::unexpected(wrote.error());
    }
    out.append(1024, '\0');
    return out;
}

} // namespace ws
