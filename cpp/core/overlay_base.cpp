// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/overlay_base.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <optional>

#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/sysx.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

constexpr std::string_view kStagePrefix = ".overlay-stage-";
constexpr std::string_view kStageSuffix = ".upload";
constexpr int64_t kMaxProjectName = 64;
constexpr int64_t kMaxRequest = 64LL << 10;
constexpr int kTmpfsMagic = 0x01021994;

std::string join_path(std::string_view dir, std::string_view name) {
    std::string out(dir);
    if (out.empty() || out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

std::string directory_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

IoError err_text(int errno_value, std::string text) { return IoError{errno_value, std::move(text)}; }

IoError err_errno(int errno_value) { return IoError{errno_value}; }

std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == "." || path == "/") {
        return {};
    }
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
        if (prefix.empty() || prefix == "/") {
            continue;
        }
        if (::mkdir(prefix.c_str(), 0700) == 0) {
            continue;
        }
        if (errno != EEXIST) {
            return std::unexpected(err_errno(errno));
        }
        struct stat st {};
        if (::lstat(prefix.c_str(), &st) != 0) {
            return std::unexpected(err_errno(errno));
        }
        if (!S_ISDIR(st.st_mode)) {
            return std::unexpected(err_errno(ENOTDIR));
        }
    }
    return {};
}

bool project_name_ok(std::string_view name) {
    if (name.empty() || name.size() > static_cast<std::size_t>(kMaxProjectName)) {
        return false;
    }
    const auto head = static_cast<unsigned char>(name[0]);
    if (!std::islower(head) && !std::isdigit(head)) {
        return false;
    }
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (!std::islower(u) && !std::isdigit(u) && c != '-') {
            return false;
        }
    }
    return true;
}

bool is_overlay_stage(std::string_view name) {
    return name.starts_with(kStagePrefix) && name.ends_with(kStageSuffix);
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool equal_fold(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string trim_space(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string clip_client(std::string_view text) {
    constexpr std::size_t kClip = 64;
    if (text.size() <= kClip) {
        return std::string(text);
    }
    return std::string(text.substr(0, kClip)) + "...(" + std::to_string(text.size() - kClip) + " more bytes)";
}

bool hex_ok(std::string_view text) {
    if (text.size() != 64) {
        return false;
    }
    for (char c : text) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

// encoding/json Indent of a compact document, prefix "" indent " ".
// Strings are copied whole so a colon inside one is not punctuation.
std::string indent_compact(std::string_view src) {
    std::string dst;
    bool need_indent = false;
    int depth = 0;
    auto newline = [&](int at) {
        dst.push_back('\n');
        dst.append(static_cast<std::size_t>(at), ' ');
    };
    for (std::size_t i = 0; i < src.size();) {
        const char c = src[i];
        // Go indents before the next token, and a string is one token: the
        // newline belongs before the opening quote, never between the key and
        // the colon (encoding/json appendIndent).
        if (need_indent && c != '}' && c != ']') {
            need_indent = false;
            ++depth;
            newline(depth);
        }
        if (c == '"') {
            dst.push_back(c);
            ++i;
            while (i < src.size()) {
                const char s = src[i];
                dst.push_back(s);
                ++i;
                if (s == '\\' && i < src.size()) {
                    dst.push_back(src[i]);
                    ++i;
                    continue;
                }
                if (s == '"') {
                    break;
                }
            }
            continue;
        }
        if (c == '{' || c == '[') {
            need_indent = true;
            dst.push_back(c);
        } else if (c == ',') {
            dst.push_back(c);
            newline(depth);
        } else if (c == ':') {
            dst.append(": ");
        } else if (c == '}' || c == ']') {
            if (need_indent) {
                need_indent = false;
            } else {
                --depth;
                newline(depth);
            }
            dst.push_back(c);
        } else {
            dst.push_back(c);
        }
        ++i;
    }
    return dst;
}

std::string with_newline(std::string text) {
    if (text.empty() || text.back() != '\n') {
        text.push_back('\n');
    }
    return text;
}

ws::json::Value version_json(const OverlayVersion &version) {
    return ws::json::Value::object({
        {"n", ws::json::Value::integer(version.n)},
        {"key", ws::json::Value::string(version.key)},
        {"sha256", ws::json::Value::string(version.sha256)},
        {"bytes", ws::json::Value::integer(version.bytes)},
    });
}

std::string marshal_versions(const OverlayVersions &versions) {
    ws::json::Value list = versions.versions_null ? ws::json::Value::null()
                                                  : ws::json::Value::array({});
    if (!versions.versions_null) {
        std::vector<ws::json::Value> rows;
        rows.reserve(versions.versions.size());
        for (const OverlayVersion &version : versions.versions) {
            rows.push_back(version_json(version));
        }
        list = ws::json::Value::array(std::move(rows));
    }
    const ws::json::Value body = ws::json::Value::object({{"versions", std::move(list)}});
    return with_newline(indent_compact(body.dump()));
}

bool parse_version(const ws::json::Value &row, OverlayVersion &out, std::string &why) {
    if (!row.is_object()) {
        why = "version row is not an object";
        return false;
    }
    const ws::json::Value *n = row.field("n");
    const ws::json::Value *key = row.field("key");
    const ws::json::Value *sha = row.field("sha256");
    const ws::json::Value *bytes = row.field("bytes");
    if (n == nullptr || n->kind() != ws::json::Value::Kind::Int) {
        why = "version n is not an integer";
        return false;
    }
    if (key != nullptr && key->kind() != ws::json::Value::Kind::String) {
        why = "version key is not a string";
        return false;
    }
    if (sha != nullptr && sha->kind() != ws::json::Value::Kind::String) {
        why = "version sha256 is not a string";
        return false;
    }
    if (bytes != nullptr && bytes->kind() != ws::json::Value::Kind::Int) {
        why = "version bytes is not an integer";
        return false;
    }
    out.n = n->integer();
    out.key = key == nullptr ? std::string{} : key->str();
    out.sha256 = sha == nullptr ? std::string{} : sha->str();
    out.bytes = bytes == nullptr ? 0 : bytes->integer();
    return true;
}

// --- sha256 (FIPS 180-4). No libcrypto: the core link line does not have it. ---

struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t block[64]{};
    std::size_t fill = 0;
    uint64_t bits = 0;
};

uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

void sha256_block(Sha256 &s, const uint8_t *p) {
    static constexpr uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(p[4 * i]) << 24) | (uint32_t(p[4 * i + 1]) << 16) |
               (uint32_t(p[4 * i + 2]) << 8) | uint32_t(p[4 * i + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s.h[0], b = s.h[1], c = s.h[2], d = s.h[3];
    uint32_t e = s.h[4], f = s.h[5], g = s.h[6], hh = s.h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
        const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s.h[0] += a;
    s.h[1] += b;
    s.h[2] += c;
    s.h[3] += d;
    s.h[4] += e;
    s.h[5] += f;
    s.h[6] += g;
    s.h[7] += hh;
}

void sha256_update(Sha256 &s, const uint8_t *data, std::size_t n) {
    s.bits += uint64_t(n) * 8;
    while (n > 0) {
        const std::size_t room = 64 - s.fill;
        const std::size_t take = std::min(room, n);
        std::memcpy(s.block + s.fill, data, take);
        s.fill += take;
        data += take;
        n -= take;
        if (s.fill == 64) {
            sha256_block(s, s.block);
            s.fill = 0;
        }
    }
}

std::string sha256_hex(Sha256 &s) {
    uint64_t bits = s.bits;
    uint8_t one = 0x80;
    sha256_update(s, &one, 1);
    uint8_t zero = 0;
    while (s.fill != 56) {
        sha256_update(s, &zero, 1);
    }
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) {
        len[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    }
    // The length is not counted into s.bits: update would add 64 bits.
    std::memcpy(s.block + s.fill, len, 8);
    sha256_block(s, s.block);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (int i = 0; i < 8; ++i) {
        for (int b = 0; b < 4; ++b) {
            const uint8_t byte = static_cast<uint8_t>(s.h[i] >> (24 - 8 * b));
            out[static_cast<std::size_t>(i * 8 + b * 2)] = kHex[byte >> 4];
            out[static_cast<std::size_t>(i * 8 + b * 2 + 1)] = kHex[byte & 0xf];
        }
    }
    return out;
}

enum class ReadIdle { Ok, Idle, TooLarge, Io };

struct ReadIdleResult {
    ReadIdle kind = ReadIdle::Ok;
    int errno_value = 0;
    int64_t n = 0;
    std::string sha256;
};

// readIdle (modules.go). poll is called here because the fork's poll_zero
// waits zero and R9 forbids adding a timeout wrapper to the fork.
ReadIdleResult read_idle(int fd, std::chrono::milliseconds idle, int64_t limit, int dst,
                         bool hash) {
    ReadIdleResult out;
    Sha256 dig;
    std::vector<char> buf(1 << 20);
    for (;;) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int waited = ::poll(&pfd, 1, static_cast<int>(idle.count()));
        if (waited < 0) {
            if (errno == EINTR) {
                continue;
            }
            out.kind = ReadIdle::Io;
            out.errno_value = errno;
            return out;
        }
        if (waited == 0) {
            out.kind = ReadIdle::Idle;
            return out;
        }
        const ssize_t got = ::read(fd, buf.data(), buf.size());
        if (got < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            out.kind = ReadIdle::Io;
            out.errno_value = errno;
            return out;
        }
        if (got == 0) {
            out.kind = ReadIdle::Ok;
            if (hash) {
                out.sha256 = sha256_hex(dig);
            }
            return out;
        }
        if (out.n > limit - got) {
            out.kind = ReadIdle::TooLarge;
            return out;
        }
        if (dst >= 0) {
            std::string_view chunk(buf.data(), static_cast<std::size_t>(got));
            if (auto wrote = ovl::sys::stdfs::write_all(dst, chunk); !wrote) {
                out.kind = ReadIdle::Io;
                out.errno_value = wrote.error();
                return out;
            }
        }
        if (hash) {
            sha256_update(dig, reinterpret_cast<const uint8_t *>(buf.data()), static_cast<std::size_t>(got));
        }
        out.n += got;
    }
}

std::string go_seconds(std::chrono::seconds idle) {
    if (idle.count() <= 0) {
        return "0s";
    }
    return std::to_string(idle.count()) + "s";
}

bool local_path(std::string_view path) {
    if (path.empty() || path.starts_with('/')) {
        return false;
    }
    // filepath.Clean, enough for the members a tar names: collapse . and ..,
    // and reject a result that leaves the tree.
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        if (i >= path.size()) {
            break;
        }
        const std::size_t slash = path.find('/', i);
        const std::string part(path.substr(i, slash == std::string_view::npos ? path.size() - i : slash - i));
        i = slash == std::string_view::npos ? path.size() : slash;
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (parts.empty()) {
                return false;
            }
            parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }
    return true;
}

// archive/tar parseOctal: trim leading and trailing NUL and space, then the
// remainder is an octal integer. A non-digit is a header error (-1).
int64_t parse_octal(const char *field, std::size_t n) {
    std::size_t begin = 0;
    std::size_t end = n;
    while (begin < end && (field[begin] == '\0' || field[begin] == ' ')) {
        ++begin;
    }
    while (end > begin && (field[end - 1] == '\0' || field[end - 1] == ' ')) {
        --end;
    }
    if (begin == end) {
        return 0;
    }
    int64_t v = 0;
    for (std::size_t i = begin; i < end; ++i) {
        const char c = field[i];
        if (c < '0' || c > '7') {
            return -1;
        }
        if (v > (INT64_MAX >> 3)) {
            return -1;
        }
        v = (v << 3) + (c - '0');
    }
    return v;
}

// archive/tar parseNumeric: high bit set means base-256 two's complement,
// big-endian, the first byte's low 7 bits included. Otherwise octal.
std::optional<int64_t> parse_numeric(const char *field, std::size_t n) {
    if (n > 0 && (static_cast<unsigned char>(field[0]) & 0x80) != 0) {
        const unsigned char inv = (static_cast<unsigned char>(field[0]) & 0x40) != 0 ? 0xff : 0x00;
        uint64_t x = 0;
        for (std::size_t i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(field[i]) ^ inv;
            if (i == 0) {
                c = static_cast<unsigned char>(c & 0x7f);
            }
            if ((x >> 56) > 0) {
                return std::nullopt;
            }
            x = (x << 8) | c;
        }
        if ((x >> 63) > 0) {
            return std::nullopt;
        }
        if (inv == 0xff) {
            return static_cast<int64_t>(~x);
        }
        return static_cast<int64_t>(x);
    }
    const int64_t octal = parse_octal(field, n);
    if (octal < 0) {
        return std::nullopt;
    }
    return octal;
}

bool tar_checksum_ok(const char header[512]) {
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) {
        sum += (i >= 148 && i < 156) ? static_cast<unsigned char>(' ')
                                     : static_cast<unsigned char>(header[i]);
    }
    const int64_t stored = parse_octal(header + 148, 8);
    return stored >= 0 && static_cast<unsigned>(stored) == sum;
}

std::string tar_name(const char header[512]) {
    std::string name(header, header + 100);
    name.resize(name.find('\0'));
    const std::string magic(header + 257, header + 263);
    if (magic.starts_with("ustar")) {
        std::string prefix(header + 345, header + 500);
        prefix.resize(prefix.find('\0'));
        if (!prefix.empty()) {
            return prefix + "/" + name;
        }
    }
    return name;
}

struct TarMember {
    std::string name;
    char typeflag = '0';
};

IoError tar_read_error(std::string why) {
    return err_text(EINVAL, "overlay create: read the tar: " + std::move(why));
}

// Skip N bytes with a fixed buffer. A declared size is never an allocation:
// a truncated member returns on the first short read, it does not walk N.
std::expected<void, IoError> skip_exact(int fd, int64_t n) {
    char buf[1 << 16];
    while (n > 0) {
        const std::size_t chunk = static_cast<std::size_t>(std::min<int64_t>(n, static_cast<int64_t>(sizeof buf)));
        const ssize_t got = ::read(fd, buf, chunk);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(tar_read_error(IoError{errno}.to_string()));
        }
        if (got == 0) {
            return std::unexpected(tar_read_error("unexpected EOF"));
        }
        n -= got;
    }
    return {};
}

std::expected<std::string, IoError> read_meta(int fd, int64_t size) {
    // Pax and GNU long-name bodies are the header's metadata, not the member.
    // A declared size past this cap is refused without an allocation of that
    // size. Go's readSpecialFile would read it; a base does not need a
    // multi-megabyte extended header, and the refusal is the same class as a
    // header Go cannot use.
    constexpr int64_t kMetaCap = 1 << 20;
    if (size > kMetaCap) {
        return std::unexpected(tar_read_error("extended header too large"));
    }
    std::string body(static_cast<std::size_t>(size), '\0');
    std::size_t filled = 0;
    while (filled < body.size()) {
        const ssize_t n = ::read(fd, body.data() + filled, body.size() - filled);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(tar_read_error(IoError{errno}.to_string()));
        }
        if (n == 0) {
            return std::unexpected(tar_read_error("unexpected EOF"));
        }
        filled += static_cast<std::size_t>(n);
    }
    const int64_t pad = (512 - (size % 512)) % 512;
    if (auto skipped = skip_exact(fd, pad); !skipped) {
        return std::unexpected(skipped.error());
    }
    return body;
}

// parsePAXRecord (strconv.go). Returns false when the record is not one Go accepts.
bool parse_pax_record(std::string_view text, std::string &key, std::string &value, std::string_view &rest) {
    const std::size_t sp = text.find(' ');
    if (sp == std::string_view::npos || sp == 0) {
        return false;
    }
    int64_t n = 0;
    for (std::size_t i = 0; i < sp; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        n = n * 10 + (text[i] - '0');
    }
    if (n < 5 || static_cast<std::size_t>(n) > text.size()) {
        return false;
    }
    const std::string_view rec = text.substr(0, static_cast<std::size_t>(n));
    if (rec.back() != '\n') {
        return false;
    }
    const std::string_view body = rec.substr(sp + 1, rec.size() - sp - 2);
    const std::size_t eq = body.find('=');
    if (eq == std::string_view::npos || eq == 0) {
        return false;
    }
    key = std::string(body.substr(0, eq));
    value = std::string(body.substr(eq + 1));
    rest = text.substr(static_cast<std::size_t>(n));
    return true;
}

std::expected<void, IoError> apply_pax(std::string_view text, std::string &pending_name, bool &have_name,
                                       std::optional<int64_t> &pending_size) {
    while (!text.empty()) {
        std::string key;
        std::string value;
        std::string_view rest;
        if (!parse_pax_record(text, key, value, rest)) {
            return std::unexpected(tar_read_error("invalid header"));
        }
        text = rest;
        if (value.empty()) {
            continue;
        }
        if (key == "path") {
            pending_name = value;
            have_name = true;
        } else if (key == "size") {
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
                return std::unexpected(tar_read_error("invalid header"));
            }
            int64_t n = 0;
            for (char c : value) {
                if (n > (INT64_MAX - (c - '0')) / 10) {
                    return std::unexpected(tar_read_error("invalid header"));
                }
                n = n * 10 + (c - '0');
            }
            pending_size = n;
        }
    }
    return {};
}

std::string gnu_special_name(std::string body) {
    const std::size_t nul = body.find('\0');
    if (nul != std::string::npos) {
        body.resize(nul);
    }
    return body;
}

// One pass, the shape of archive/tar Reader.Next. A member body is skipped
// with skip_exact when the next header is read, never stored. Type and path
// are decided before that skip, which is when Go's Next returns the header.
std::expected<std::vector<TarMember>, IoError> read_tar_members(std::string_view path) {
    auto opened = ovl::sys::stdfs::open(path, O_RDONLY, 0);
    if (!opened) {
        return std::unexpected(err_errno(opened.error()));
    }
    const int fd = opened->as_raw_fd();
    std::vector<TarMember> members;
    int64_t pending_skip = 0;
    std::string pending_name;
    bool have_name = false;
    std::optional<int64_t> pending_size;
    for (;;) {
        if (pending_skip > 0) {
            if (auto skipped = skip_exact(fd, pending_skip); !skipped) {
                return std::unexpected(skipped.error());
            }
            const int64_t pad = (512 - (pending_skip % 512)) % 512;
            if (auto skipped = skip_exact(fd, pad); !skipped) {
                return std::unexpected(skipped.error());
            }
            pending_skip = 0;
        }
        char header[512];
        std::size_t got = 0;
        while (got < 512) {
            const ssize_t n = ::read(fd, header + got, 512 - got);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return std::unexpected(tar_read_error(IoError{errno}.to_string()));
            }
            if (n == 0) {
                if (got == 0) {
                    return members;
                }
                return std::unexpected(tar_read_error("unexpected EOF"));
            }
            got += static_cast<std::size_t>(n);
        }
        bool zero = true;
        for (char c : header) {
            if (c != 0) {
                zero = false;
                break;
            }
        }
        if (zero) {
            return members;
        }
        if (!tar_checksum_ok(header)) {
            return std::unexpected(tar_read_error("invalid header checksum"));
        }
        char typeflag = header[156] == '\0' ? '0' : header[156];
        const auto size = parse_numeric(header + 124, 12);
        if (!size || *size < 0) {
            return std::unexpected(tar_read_error("invalid size"));
        }
        // 'x' is a pax extended header for the next member. 'L' and 'K' are
        // GNU long name and long link; neither is a member validateOverlayTar
        // sees. 'g' is yielded, and that type is not one a base takes.
        if (typeflag == 'x' || typeflag == 'X') {
            auto body = read_meta(fd, *size);
            if (!body) {
                return std::unexpected(body.error());
            }
            if (auto applied = apply_pax(*body, pending_name, have_name, pending_size); !applied) {
                return std::unexpected(applied.error());
            }
            continue;
        }
        if (typeflag == 'L' || typeflag == 'K') {
            auto body = read_meta(fd, *size);
            if (!body) {
                return std::unexpected(body.error());
            }
            if (typeflag == 'L') {
                pending_name = gnu_special_name(std::move(*body));
                have_name = true;
            }
            continue;
        }
        std::string name = have_name ? pending_name : tar_name(header);
        if (typeflag == '0' && !name.empty() && name.back() == '/') {
            typeflag = '5';
        }
        const int64_t logical = pending_size ? *pending_size : *size;
        if (logical < 0) {
            return std::unexpected(tar_read_error("invalid size"));
        }
        have_name = false;
        pending_name.clear();
        pending_size.reset();
        TarMember member;
        member.typeflag = typeflag;
        member.name = std::move(name);
        members.push_back(std::move(member));
        pending_skip = logical;
    }
}

std::expected<ovl::sys::UniqueFd, IoError> lock_file(const OverlayConfig &cfg, std::string_view name,
                                                     std::string_view what,
                                                     std::chrono::milliseconds timeout) {
    const std::string locks = join_path(cfg.layout.state, "locks");
    if (auto made = mkdir_all_0700(locks); !made) {
        return std::unexpected(made.error());
    }
    const std::string path = join_path(locks, name);
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(err_text(opened.error(), "open " + std::string(what) + " lock: " +
                                                            IoError{opened.error()}.to_string()));
    }
    if (auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, timeout, what, path); !locked) {
        return std::unexpected(locked.error());
    }
    return std::move(*opened);
}

std::expected<ovl::sys::UniqueFd, IoError> lock_file(const OverlayConfig &cfg, std::string_view name,
                                                     std::string_view what) {
    return lock_file(cfg, name, what, cfg.lock_timeout);
}

std::string byte_refusal(int64_t declared, std::string_view dir, int64_t byte_limit) {
    return "overlay create: the declared " + std::to_string(declared) +
           " bytes exceed the remaining overlay archive byte budget under " + std::string(dir) +
           " (limit " + std::to_string(byte_limit) + " bytes)";
}

std::string entry_refusal(std::string_view dir, int entry_limit) {
    return "overlay create: the overlay archive entry budget under " + std::string(dir) +
           " is exhausted (limit " + std::to_string(entry_limit) + " directories and payload files)";
}

std::expected<void, IoError> charge_payload(const std::string &dir, int64_t &remaining, int &entries_left,
                                            int64_t declared, int64_t byte_limit, int entry_limit) {
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        if (listing.error() == ENOENT) {
            return {};
        }
        return std::unexpected(err_text(listing.error(), "overlay create: scan archive directory " + dir + ": " +
                                                             IoError{listing.error()}.to_string()));
    }
    for (const ovl::sys::stdfs::DirEntry &file : *listing) {
        if (!file.name.ends_with(".tar") && !file.name.starts_with(".incoming-")) {
            continue;
        }
        if (!file.ok()) {
            if (file.metadata.error() == ENOENT) {
                continue;
            }
            return std::unexpected(err_text(file.metadata.error(), "overlay create: account for archive " + dir +
                                                                       "/" + file.name + ": " +
                                                                       IoError{file.metadata.error()}.to_string()));
        }
        if (!S_ISREG(file.metadata->st_mode)) {
            return std::unexpected(err_text(EINVAL, "overlay create: archive " + dir + "/" + file.name +
                                                        " is not a regular file"));
        }
        const int64_t size = file.metadata->st_size;
        if (size > remaining) {
            return std::unexpected(err_text(EDQUOT, byte_refusal(declared, directory_of(dir), byte_limit)));
        }
        remaining -= size;
        --entries_left;
        if (entries_left < 0) {
            return std::unexpected(err_text(EDQUOT, entry_refusal(directory_of(dir), entry_limit)));
        }
    }
    return {};
}

std::expected<StageFile, IoError> create_stage(const std::string &dir, int64_t declared) {
    auto random = ovl::sys::stdfs::open("/dev/urandom", O_RDONLY, 0);
    if (!random) {
        return std::unexpected(err_errno(random.error()));
    }
    for (int attempt = 0; attempt < 16; ++attempt) {
        unsigned char bytes[8];
        std::size_t filled = 0;
        while (filled < sizeof bytes) {
            const ssize_t n = ::read(random->as_raw_fd(), bytes + filled, sizeof bytes - filled);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return std::unexpected(err_errno(errno));
            }
            if (n == 0) {
                return std::unexpected(err_errno(EIO));
            }
            filled += static_cast<std::size_t>(n);
        }
        static constexpr char kHex[] = "0123456789abcdef";
        std::string name(kStagePrefix);
        for (unsigned char b : bytes) {
            name.push_back(kHex[b >> 4]);
            name.push_back(kHex[b & 0xf]);
        }
        name.append(kStageSuffix);
        const std::string path = join_path(dir, name);
        auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (!opened) {
            if (opened.error() == EEXIST) {
                continue;
            }
            return std::unexpected(err_errno(opened.error()));
        }
        if (::flock(opened->as_raw_fd(), LOCK_EX | LOCK_NB) != 0) {
            const int flock_errno = errno;
            (void)ovl::sys::stdfs::remove_file(path);
            return std::unexpected(err_text(flock_errno, "overlay create: reserve archive staging: " +
                                                             IoError{flock_errno}.to_string()));
        }
        if (auto truncated = ovl::sys::ftruncate(opened->as_raw_fd(), declared); !truncated) {
            (void)ovl::sys::stdfs::remove_file(path);
            return std::unexpected(err_text(truncated.error().err, "overlay create: reserve archive staging: " +
                                                                       truncated.error().to_string()));
        }
        StageFile stage;
        stage.fd = std::move(*opened);
        stage.path = path;
        return stage;
    }
    return std::unexpected(err_errno(EEXIST));
}

std::expected<void, IoError> reap_overlay_stages(const std::string &dir) {
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        return std::unexpected(err_errno(listing.error()));
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        if (!is_overlay_stage(entry.name) || !entry.ok() || !S_ISREG(entry.metadata->st_mode)) {
            continue;
        }
        auto opened = ovl::sys::stdfs::open(entry.path, O_RDONLY | O_NOFOLLOW, 0);
        if (!opened) {
            if (opened.error() == ENOENT) {
                continue;
            }
            return std::unexpected(err_errno(opened.error()));
        }
        if (::flock(opened->as_raw_fd(), LOCK_EX | LOCK_NB) == 0) {
            if (auto removed = ovl::sys::stdfs::remove_file(entry.path); !removed && removed.error() != ENOENT) {
                return std::unexpected(err_text(removed.error(), "overlay: reclaim staging file " + entry.path +
                                                                     ": " + IoError{removed.error()}.to_string()));
            }
        } else if (errno != EWOULDBLOCK && errno != EAGAIN) {
            return std::unexpected(err_text(errno, "overlay: reclaim staging file " + entry.path + ": " +
                                                       IoError{errno}.to_string()));
        }
    }
    return {};
}




std::string record_path(const OverlayConfig &cfg, std::string_view name) {
    return join_path(cfg.layout.projects, std::string(name) + ".json");
}

std::expected<OverlayProject, IoError> load_overlay_project(const OverlayConfig &cfg, std::string_view name) {
    const std::string path = record_path(cfg, name);
    auto bytes = ovl::sys::stdfs::read_to_string(path);
    if (!bytes) {
        return std::unexpected(err_errno(bytes.error()));
    }
    auto parsed = ws::json::parse(*bytes);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path + ": " +
                                                    (parsed ? "not an object" : parsed.error())));
    }
    OverlayProject project;
    project.name = std::string(name);
    if (const ws::json::Value *file = parsed->field("file")) {
        if (file->kind() != ws::json::Value::Kind::String) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                        ": file is not a string"));
        }
        project.file = file->str();
    }
    if (const ws::json::Value *epoch = parsed->field("epoch")) {
        if (epoch->kind() != ws::json::Value::Kind::Int) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                        ": epoch is not an integer"));
        }
        project.epoch = epoch->integer();
    }
    if (const ws::json::Value *down = parsed->field("down")) {
        if (down->kind() != ws::json::Value::Kind::Bool) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                        ": down is not a bool"));
        }
        project.down = down->boolean();
    }
    if (const ws::json::Value *owner = parsed->field("owner")) {
        if (owner->kind() != ws::json::Value::Kind::Int) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                        ": owner is not an integer"));
        }
        project.owner = owner->integer();
    }
    if (const ws::json::Value *kind = parsed->field("kind")) {
        if (kind->kind() != ws::json::Value::Kind::String) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                        ": kind is not a string"));
        }
        project.kind = kind->str();
    }
    return project;
}

std::expected<void, IoError> save_project(const OverlayConfig &cfg, const OverlayProject &project) {
    std::vector<std::pair<std::string, ws::json::Value>> fields = {
        {"file", ws::json::Value::string(project.file)},
        {"epoch", ws::json::Value::integer(project.epoch)},
        {"down", ws::json::Value::boolean(project.down)},
    };
    if (project.owner != 0) {
        fields.emplace_back("owner", ws::json::Value::integer(project.owner));
    }
    if (!project.kind.empty()) {
        fields.emplace_back("kind", ws::json::Value::string(project.kind));
    }
    const std::string body = with_newline(ws::json::Value::object(std::move(fields)).dump());
    if (auto made = mkdir_all_0700(cfg.layout.projects); !made) {
        return made;
    }
    return atomic_write(record_path(cfg, project.name), body);
}

struct ParsedFile {
    std::string project;
    std::string path;
    std::string restart;
    int64_t version = 0;
};

std::expected<ParsedFile, IoError> parse_project_file(std::string_view text);


std::expected<ParsedFile, IoError> parse_project_file(std::string_view text) {
    ParsedFile out;
    bool saw_project = false;
    bool saw_path = false;
    bool saw_version = false;
    bool saw_restart = false;
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t nl = text.find('\n', i);
        if (nl == std::string_view::npos) {
            nl = text.size();
        }
        std::string_view line = text.substr(i, nl - i);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        i = nl < text.size() ? nl + 1 : text.size();
        if (line.empty() || line.starts_with('#')) {
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return std::unexpected(err_text(EINVAL, "up: project file: a line is not key: value"));
        }
        std::string_view key = line.substr(0, colon);
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
            value.remove_prefix(1);
        }
        if (key == "project") {
            out.project = std::string(value);
            saw_project = true;
        } else if (key == "path") {
            out.path = std::string(value);
            saw_path = true;
        } else if (key == "version") {
            if (value.empty() || value.find_first_not_of("0123456789") != std::string_view::npos) {
                return std::unexpected(err_text(EINVAL, "up: project file: version is not an integer"));
            }
            out.version = 0;
            for (char c : value) {
                out.version = out.version * 10 + (c - '0');
            }
            saw_version = true;
        } else if (key == "restart") {
            out.restart = std::string(value);
            saw_restart = true;
        } else if (key == "folder") {
            // Nested YAML is not this slice's parser. A bare scalar is accepted
            // so a file the engine would accept is not refused for a key this
            // slice does not act on.
            if (value.empty()) {
                return std::unexpected(err_text(
                    EINVAL, "up: project file: nested key folder is not parsed by the overlay slice"));
            }
        } else {
            return std::unexpected(err_text(EINVAL, "up: project file: field " + std::string(key) + " not found"));
        }
    }
    if (!saw_project || !saw_path || !saw_version) {
        return std::unexpected(err_text(EINVAL, "up: project file must name version, project and path"));
    }
    if (!saw_version || out.version != 1) {
        return std::unexpected(err_text(EINVAL, "version must be 1, got " + std::to_string(out.version)));
    }
    if (saw_restart && out.restart != "no" && out.restart != "unless-stopped") {
        return std::unexpected(err_text(EINVAL, "restart must be no or unless-stopped, got \"" +
                                                    clip_client(out.restart) + "\""));
    }
    if (!project_name_ok(out.project)) {
        return std::unexpected(err_text(EINVAL, "project " + clip_client(out.project) +
                                                    " must match ^[a-z0-9][a-z0-9-]{0,63}$"));
    }
    for (const std::string_view prefix : {"flat-", "build-", "ckpt-", "arch-", "rest-"}) {
        if (out.project.starts_with(prefix)) {
            return std::unexpected(err_text(EINVAL, "project \"" + clip_client(out.project) + "\" starts with " +
                                                        std::string(prefix) + ", a reserved snapshot prefix"));
        }
    }
    if (out.path.empty() || out.path.front() != '/') {
        return std::unexpected(err_text(EINVAL, "path " + clip_client(out.path) + " must be an absolute canonical path"));
    }
    return out;
}

std::expected<void, IoError> prepare_path(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return std::unexpected(err_text(EINVAL, "up: path " + std::string(path) + " must be absolute"));
    }
    std::string built;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        if (i >= path.size()) {
            break;
        }
        const std::size_t slash = path.find('/', i);
        const std::string part(path.substr(i, slash == std::string_view::npos ? path.size() - i : slash - i));
        i = slash == std::string_view::npos ? path.size() : slash + 1;
        if (part.empty() || part == "." || part == "..") {
            return std::unexpected(err_text(EINVAL, "up: path " + std::string(path) + " is not canonical"));
        }
        built.push_back('/');
        built += part;
        struct stat st {};
        if (::lstat(built.c_str(), &st) != 0) {
            if (errno != ENOENT) {
                return std::unexpected(err_text(errno, "up: path " + std::string(path) + ": " + IoError{errno}.to_string()));
            }
            if (::mkdir(built.c_str(), 0700) != 0 && errno != EEXIST) {
                return std::unexpected(err_text(errno, "up: path " + std::string(path) + ": " + IoError{errno}.to_string()));
            }
            continue;
        }
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            return std::unexpected(err_text(EINVAL, "up: path " + std::string(path) + ": " + built +
                                                        " is a symlink or not a directory; symlinks are refused in the build path"));
        }
    }
    struct stat st {};
    if (::stat(std::string(path).c_str(), &st) != 0) {
        return std::unexpected(err_errno(errno));
    }
    if (st.st_uid != static_cast<uid_t>(::geteuid())) {
        return std::unexpected(err_text(EPERM, "up: path " + std::string(path) + " belongs to uid " +
                                                   std::to_string(st.st_uid) + ", not to the service"));
    }
    if (::chmod(std::string(path).c_str(), 0700) != 0) {
        return std::unexpected(err_errno(errno));
    }
    return {};
}

std::string shadow_root_of(const OverlayConfig &cfg) {
    if (!cfg.shadow_root.empty()) {
        return cfg.shadow_root;
    }
    if (!cfg.layout.root.empty()) {
        struct statfs fs {};
        if (::statfs(cfg.layout.root.c_str(), &fs) == 0 && fs.f_type != kTmpfsMagic) {
            return join_path(directory_of(cfg.layout.root), "shadow");
        }
    }
    return cfg.layout.projects;
}

bool managed_lease_key(std::string_view name, std::string &key) {
    auto hex32 = [](std::string_view text) {
        if (text.size() < 32) {
            return false;
        }
        for (std::size_t i = 0; i < 32; ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(text[i]))) {
                return false;
            }
        }
        return true;
    };
    for (std::string_view prefix : {"build-", "ckpt-", "arch-", "rest-"}) {
        if (name.starts_with(prefix) && hex32(name.substr(prefix.size()))) {
            key = std::string(name.substr(0, prefix.size() + 32));
            return true;
        }
    }
    return false;
}

std::string utc_rfc3339() {
    const ws::sysx::Realtime now = ws::sysx::realtime_clock();
    struct tm tm {};
    if (::gmtime_r(&now.sec, &tm) == nullptr) {
        return "1970-01-01T00:00:00Z";
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::expected<std::string, IoError> read_all_fd(int fd, int64_t limit) {
    std::string out;
    char buf[8192];
    while (static_cast<int64_t>(out.size()) <= limit) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(err_errno(errno));
        }
        if (n == 0) {
            return out;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

bool snapshot_missing(const IoError &error) { return error.errno_value == ENOENT; }

std::expected<ProjectRecord, IoError> load_project(const OverlayConfig &cfg, std::string_view name) {
    const std::string path = record_path(cfg, name);
    auto bytes = ovl::sys::stdfs::read_to_string(path);
    if (!bytes) {
        return std::unexpected(err_errno(bytes.error()));
    }
    auto parsed = ws::json::parse(*bytes);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse its record: " +
                                                    (parsed ? "not an object" : parsed.error())));
    }
    ProjectRecord record;
    if (const ws::json::Value *file = parsed->field("file")) {
        if (file->kind() != ws::json::Value::Kind::String) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse its record: "
                                                    "file is not a string"));
        }
        record.file = file->str();
    }
    if (const ws::json::Value *epoch = parsed->field("epoch")) {
        if (epoch->kind() != ws::json::Value::Kind::Int) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse its record: "
                                                    "epoch is not an integer"));
        }
        record.epoch = epoch->integer();
    }
    if (const ws::json::Value *down = parsed->field("down")) {
        if (down->kind() != ws::json::Value::Kind::Bool) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse its record: "
                                                    "down is not a bool"));
        }
        record.down = down->boolean();
    }
    if (const ws::json::Value *kind = parsed->field("kind")) {
        if (kind->kind() != ws::json::Value::Kind::String) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse its record: "
                                                    "kind is not a string"));
        }
        record.kind = kind->str();
    }
    // parseProjectFile: the stored file is what declares the base's kind, and
    // a file this build cannot follow is a project that does not load.
    if (auto file = parse_project_file(record.file); !file) {
        return std::unexpected(err_text(EINVAL, "stored file of project " + std::string(name) + ": " +
                                                    file.error().to_string()));
    }
    return record;
}

} // namespace

const OverlayVersion *OverlayVersions::current() const {
    if (versions.empty()) {
        return nullptr;
    }
    return &versions.back();
}

const OverlayVersion *OverlayVersions::get(int64_t n) const {
    for (const OverlayVersion &version : versions) {
        if (version.n == n) {
            return &version;
        }
    }
    return nullptr;
}

std::string overlay_base_dir(const OverlayConfig &cfg, std::string_view name) {
    return join_path(cfg.layout.projects, std::string(name) + ".overlay");
}

std::string overlay_versions_path(const OverlayConfig &cfg, std::string_view name) {
    return join_path(overlay_base_dir(cfg, name), "versions.json");
}

std::string overlay_tar_path(const OverlayConfig &cfg, std::string_view name, int64_t n) {
    return join_path(overlay_base_dir(cfg, name), std::to_string(n) + ".tar");
}

std::string overlay_seeded_path(const OverlayConfig &cfg, std::string_view name, int64_t n) {
    return join_path(overlay_base_dir(cfg, name), std::to_string(n) + ".seeded");
}

std::string overlay_version_key(std::string_view name, int64_t epoch, int64_t n) {
    return std::string(name) + "." + std::to_string(epoch) + ".dir-" + std::to_string(n);
}

std::expected<OverlayVersions, IoError> load_overlay_versions(const OverlayConfig &cfg, std::string_view name) {
    const std::string path = overlay_versions_path(cfg, name);
    auto bytes = ovl::sys::stdfs::read_to_string(path);
    if (!bytes) {
        if (bytes.error() == ENOENT) {
            return OverlayVersions{};
        }
        return std::unexpected(err_text(bytes.error(), "project " + std::string(name) + ": read its overlay versions: " +
                                                           IoError{bytes.error()}.to_string()));
    }
    auto parsed = ws::json::parse(*bytes);
    if (!parsed) {
        return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path + ": " + parsed.error()));
    }
    if (!parsed->is_object()) {
        return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path + ": not an object"));
    }
    OverlayVersions out;
    const ws::json::Value *list = parsed->field("versions");
    if (list == nullptr || list->is_null()) {
        return out;
    }
    if (!list->is_array()) {
        return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path +
                                                    ": versions is not an array"));
    }
    out.versions_null = false;
    for (const ws::json::Value &row : list->array()) {
        OverlayVersion version;
        std::string why;
        if (!parse_version(row, version, why)) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": parse " + path + ": " + why));
        }
        out.versions.push_back(std::move(version));
    }
    return out;
}

std::expected<void, IoError> save_overlay_versions(const OverlayConfig &cfg, std::string_view name,
                                                   const OverlayVersions &versions) {
    if (auto made = mkdir_all_0700(overlay_base_dir(cfg, name)); !made) {
        return made;
    }
    return atomic_write(overlay_versions_path(cfg, name), marshal_versions(versions));
}

bool overlay_seeded_from(const OverlayConfig &cfg, std::string_view name, int64_t n, std::string_view sha256_hex) {
    auto bytes = ovl::sys::stdfs::read_to_string(overlay_seeded_path(cfg, name, n));
    if (!bytes) {
        return false;
    }
    return equal_fold(trim_space(*bytes), sha256_hex);
}

NextVersion next_overlay_version(const OverlayVersions &versions, std::string_view hash) {
    if (const OverlayVersion *cur = versions.current()) {
        if (equal_fold(cur->sha256, hash)) {
            return NextVersion{cur->n, true};
        }
        return NextVersion{cur->n + 1, false};
    }
    return NextVersion{1, false};
}

std::expected<void, IoError> validate_overlay_declaration(int64_t declared, std::string_view sha256_hex) {
    if (declared <= 0 || sha256_hex.size() != 64) {
        return std::unexpected(err_text(EINVAL, "overlay create: the request must declare the tar's byte count and its sha256"));
    }
    if (declared > kMaxSpoolBytes) {
        return std::unexpected(err_text(EINVAL, "overlay create: the tar declares " + std::to_string(declared) +
                                                    " bytes, more than the " + std::to_string(kMaxSpoolBytes) +
                                                    " a request may carry"));
    }
    if (!hex_ok(sha256_hex)) {
        return std::unexpected(err_text(EINVAL, "overlay create: the tar's sha256 must be hexadecimal"));
    }
    return {};
}

std::expected<void, IoError> receive_overlay_tar(const OverlayConfig &cfg, int fd, int64_t declared,
                                                 std::string_view sha256_hex, int dst_fd) {
    if (auto checked = validate_overlay_declaration(declared, sha256_hex); !checked) {
        return checked;
    }
    const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(cfg.request_timeout);
    ReadIdleResult got = read_idle(fd, idle, declared, dst_fd, true);
    if (got.kind == ReadIdle::TooLarge) {
        return std::unexpected(err_text(EFBIG, "overlay create: the tar is longer than the " + std::to_string(declared) +
                                                   " bytes it declares"));
    }
    if (got.kind == ReadIdle::Idle) {
        return std::unexpected(err_text(ETIMEDOUT, "overlay create: the client sent nothing for " + go_seconds(cfg.request_timeout) +
                                                       " (request_timeout_seconds); cut off"));
    }
    if (got.kind == ReadIdle::Io) {
        return std::unexpected(err_text(got.errno_value, "overlay create: receive the tar: " + IoError{got.errno_value}.to_string()));
    }
    if (got.n != declared) {
        return std::unexpected(err_text(EINVAL, "overlay create: the tar is truncated: " + std::to_string(got.n) +
                                                    " of the " + std::to_string(declared) +
                                                    " bytes it declares (a cut transfer, not a tar without an end marker)"));
    }
    if (!equal_fold(got.sha256, sha256_hex)) {
        return std::unexpected(err_text(EINVAL, "overlay create: the tar's sha256 is " + got.sha256 + ", not the " +
                                                    clip_client(sha256_hex) + " the request declared"));
    }
    return {};
}

std::expected<void, IoError> validate_overlay_tar(std::string_view path) {
    auto members = read_tar_members(path);
    if (!members) {
        return std::unexpected(members.error());
    }
    for (const TarMember &member : *members) {
        if (member.typeflag != '0' && member.typeflag != '\0' && member.typeflag != '5' && member.typeflag != '2') {
            return std::unexpected(err_text(EINVAL, "overlay create: " + std::string(path) + " holds \"" + member.name +
                                                        "\", which is not a regular file, a directory or a symlink; a base takes only those"));
        }
        if (!local_path(member.name)) {
            return std::unexpected(err_text(EINVAL, "overlay create: " + std::string(path) + " holds \"" + member.name +
                                                        "\", a path that leaves the tree"));
        }
    }
    return {};
}

std::expected<void, IoError> check_overlay_archive_budget(const OverlayConfig &cfg, int64_t declared,
                                                          int64_t byte_limit, int entry_limit) {
    const std::string &dir = cfg.layout.projects;
    if (declared <= 0 || declared > byte_limit) {
        return std::unexpected(err_text(EDQUOT, byte_refusal(declared, dir, byte_limit)));
    }
    int64_t remaining = byte_limit - declared;
    int entries_left = entry_limit - 2;
    if (entries_left < 0) {
        return std::unexpected(err_text(EDQUOT, entry_refusal(dir, entry_limit)));
    }
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        return std::unexpected(err_text(listing.error(), "overlay create: scan archive storage " + dir + ": " +
                                                             IoError{listing.error()}.to_string()));
    }
    for (const ovl::sys::stdfs::DirEntry &base : *listing) {
        if (is_overlay_stage(base.name)) {
            if (!base.ok()) {
                if (base.metadata.error() == ENOENT) {
                    continue;
                }
                return std::unexpected(err_errno(base.metadata.error()));
            }
            if (!S_ISREG(base.metadata->st_mode)) {
                return std::unexpected(err_text(EINVAL, "overlay create: staging entry " + base.name + " is not a regular file"));
            }
            if (base.metadata->st_size > remaining) {
                return std::unexpected(err_text(EDQUOT, byte_refusal(declared, dir, byte_limit)));
            }
            remaining -= base.metadata->st_size;
            entries_left -= 2;
            if (entries_left < 0) {
                return std::unexpected(err_text(EDQUOT, entry_refusal(dir, entry_limit)));
            }
            continue;
        }
        constexpr std::string_view kSuffix = ".overlay";
        if (!base.name.ends_with(kSuffix)) {
            continue;
        }
        const std::string name = base.name.substr(0, base.name.size() - kSuffix.size());
        if (!project_name_ok(name)) {
            continue;
        }
        if (!base.ok() || !S_ISDIR(base.metadata->st_mode)) {
            return std::unexpected(err_text(EINVAL, "overlay create: archive storage " + base.path + " is not a directory"));
        }
        --entries_left;
        if (entries_left < 0) {
            return std::unexpected(err_text(EDQUOT, entry_refusal(dir, entry_limit)));
        }
        if (auto charged = charge_payload(base.path, remaining, entries_left, declared, byte_limit, entry_limit);
            !charged) {
            return charged;
        }
    }
    return {};
}

std::expected<StageFile, IoError> stage_overlay_archive(const OverlayConfig &cfg, int64_t declared,
                                                        int64_t byte_limit, int entry_limit) {
    auto lock = lock_file(cfg, "overlay-archives.lock", "overlay archive admission");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (auto reaped = reap_overlay_stages(cfg.layout.projects); !reaped) {
        return std::unexpected(reaped.error());
    }
    if (auto budget = check_overlay_archive_budget(cfg, declared, byte_limit, entry_limit); !budget) {
        return std::unexpected(budget.error());
    }
    return create_stage(cfg.layout.projects, declared);
}

std::expected<void, IoError> publish_overlay_archive(const OverlayConfig &cfg, std::string_view name,
                                                     std::string_view stage, std::string_view tar) {
    auto lock = lock_file(cfg, "overlay-archives.lock", "overlay archive publication");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (auto made = mkdir_all_0700(overlay_base_dir(cfg, name)); !made) {
        return made;
    }
    if (auto renamed = ovl::sys::stdfs::rename(stage, tar); !renamed) {
        return std::unexpected(err_errno(renamed.error()));
    }
    return {};
}

std::expected<std::map<std::string, bool>, IoError> overlay_pinned(const OverlayConfig &cfg, std::string_view name) {
    std::map<std::string, bool> referenced;
    const std::string dir = folder_state_dir(cfg.layout);
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        if (listing.error() == ENOENT) {
            return referenced;
        }
        return std::unexpected(err_errno(listing.error()));
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        const bool journal = entry.name.ends_with(".json") || entry.name.ends_with(".create") ||
                             entry.name.ends_with(".remove");
        if (!journal) {
            continue;
        }
        auto bytes = ovl::sys::stdfs::read_to_string(entry.path);
        if (!bytes) {
            if (bytes.error() == ENOENT) {
                continue;
            }
            return std::unexpected(err_text(bytes.error(), "overlay: read folder pin " + entry.path + ": " +
                                                               IoError{bytes.error()}.to_string()));
        }
        auto parsed = ws::json::parse(*bytes);
        if (!parsed || !parsed->is_object()) {
            return std::unexpected(err_text(EINVAL, "overlay: parse folder pin " + entry.path + ": " +
                                                        (parsed ? "not an object" : parsed.error())));
        }
        const ws::json::Value *project = parsed->field("project");
        const ws::json::Value *kind = parsed->field("kind");
        const ws::json::Value *generation = parsed->field("generation");
        if ((project != nullptr && project->kind() != ws::json::Value::Kind::String) ||
            (kind != nullptr && kind->kind() != ws::json::Value::Kind::String) ||
            (generation != nullptr && generation->kind() != ws::json::Value::Kind::String)) {
            return std::unexpected(err_text(EINVAL, "overlay: parse folder pin " + entry.path + ": field type"));
        }
        const std::string project_text = project == nullptr ? std::string{} : project->str();
        const std::string kind_text = kind == nullptr ? std::string{} : kind->str();
        const std::string generation_text = generation == nullptr ? std::string{} : generation->str();
        if (project_text == name && kind_text == kOverlayKind && !generation_text.empty()) {
            referenced[generation_text] = true;
        }
    }
    return referenced;
}

std::expected<std::string, IoError> overlay_generation(const OverlayConfig &cfg, const OverlayProject &project,
                                                       const SnapshotRecords &records) {
    auto versions = load_overlay_versions(cfg, project.name);
    if (!versions) {
        return std::unexpected(versions.error());
    }
    const OverlayVersion *cur = versions->current();
    if (cur == nullptr) {
        return std::string{};
    }
    const auto found = records.find(cur->key);
    if (found != records.end() && found->second == kSnapshotCommitted) {
        return cur->key;
    }
    return std::string{};
}

std::expected<std::vector<std::string>, IoError> overlay_roots(const OverlayConfig &cfg, const OverlayProject &project,
                                                               const SnapshotRecords &records) {
    auto versions = load_overlay_versions(cfg, project.name);
    if (!versions) {
        return std::unexpected(versions.error());
    }
    auto pinned = overlay_pinned(cfg, project.name);
    if (!pinned) {
        std::cerr << "overlay sweep: keeping snapshots because folder pins could not be read project="
                  << project.name << " error=" << pinned.error().to_string() << "\n";
        std::vector<std::string> roots;
        const std::string prefix = project.name + ".";
        for (const auto & [key, kind] : records) {
            if (kind != kSnapshotCommitted) {
                continue;
            }
            std::string_view bare = key;
            if (bare.starts_with("flat-")) {
                bare.remove_prefix(5);
            }
            if (bare.starts_with(prefix)) {
                roots.push_back(key);
            }
        }
        return roots;
    }
    std::vector<std::string> roots;
    const OverlayVersion *cur = versions->current();
    for (const OverlayVersion &version : versions->versions) {
        const auto found = records.find(version.key);
        if (found == records.end() || found->second != kSnapshotCommitted) {
            continue;
        }
        if ((cur != nullptr && version.n == cur->n) || pinned->contains(version.key)) {
            roots.push_back(version.key);
        }
    }
    return roots;
}

std::expected<void, IoError> reclaim_overlay_base(const OverlayConfig &cfg, Snapshotter &store,
                                                  std::string_view name) {
    auto project = load_overlay_project(cfg, name);
    if (!project) {
        if (project.error().errno_value == ENOENT) {
            return {};
        }
        return std::unexpected(project.error());
    }
    if (project->kind != kOverlayKind) {
        return {};
    }
    auto pins = overlay_pinned(cfg, name);
    if (!pins) {
        return std::unexpected(pins.error());
    }
    auto versions = load_overlay_versions(cfg, name);
    if (!versions) {
        return std::unexpected(versions.error());
    }
    const OverlayVersion *cur = versions->current();
    OverlayVersions kept;
    kept.versions_null = false;
    int64_t last = 0;
    for (const OverlayVersion &version : versions->versions) {
        if (version.n <= last || version.key != overlay_version_key(project->name, project->epoch, version.n)) {
            return std::unexpected(err_text(EINVAL, "project " + std::string(name) + ": invalid overlay version " +
                                                        std::to_string(version.n)));
        }
        last = version.n;
        const bool current = cur != nullptr && version.n == cur->n;
        if (!current && !pins->contains(version.key)) {
            auto info = store.stat(version.key);
            if (!info) {
                if (snapshot_missing(info.error())) {
                    continue;
                }
                return std::unexpected(info.error());
            }
        }
        kept.versions.push_back(version);
    }
    if (kept.versions.size() != versions->versions.size()) {
        if (auto saved = save_overlay_versions(cfg, name, kept); !saved) {
            return saved;
        }
    }
    std::map<int64_t, bool> retained;
    for (const OverlayVersion &version : kept.versions) {
        retained[version.n] = true;
    }
    const std::string dir = overlay_base_dir(cfg, name);
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        if (listing.error() == ENOENT) {
            return {};
        }
        return std::unexpected(err_errno(listing.error()));
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        if (entry.ok() && S_ISREG(entry.metadata->st_mode) && entry.name.starts_with(".incoming-")) {
            if (auto removed = ovl::sys::stdfs::remove_file(entry.path); !removed && removed.error() != ENOENT) {
                return std::unexpected(err_errno(removed.error()));
            }
            continue;
        }
        std::string stem = entry.name;
        bool payload = false;
        if (stem.ends_with(".tar")) {
            stem.resize(stem.size() - 4);
            payload = true;
        } else if (stem.ends_with(".seeded")) {
            stem.resize(stem.size() - 7);
            payload = true;
        }
        if (!payload || stem.empty() || stem.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        if (stem.size() > 1 && stem[0] == '0') {
            continue;
        }
        int64_t n = 0;
        for (char c : stem) {
            n = n * 10 + (c - '0');
        }
        if (n <= 0 || retained.contains(n) || !entry.ok() || !S_ISREG(entry.metadata->st_mode)) {
            continue;
        }
        const std::string key = overlay_version_key(project->name, project->epoch, n);
        if (pins->contains(key)) {
            continue;
        }
        auto info = store.stat(key);
        if (info) {
            continue;
        }
        if (!snapshot_missing(info.error())) {
            return std::unexpected(info.error());
        }
        if (auto removed = ovl::sys::stdfs::remove_file(entry.path); !removed && removed.error() != ENOENT) {
            return std::unexpected(err_errno(removed.error()));
        }
    }
    return {};
}

std::expected<void, IoError> reclaim_overlay_archives(const OverlayConfig &cfg, Snapshotter &store) {
    if (cfg.layout.projects.empty()) {
        return {};
    }
    auto listing = ovl::sys::stdfs::read_dir(cfg.layout.projects);
    if (!listing) {
        if (listing.error() == ENOENT) {
            return {};
        }
        return std::unexpected(err_errno(listing.error()));
    }
    std::vector<std::string> names;
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        if (!entry.name.ends_with(".json")) {
            continue;
        }
        const std::string name = entry.name.substr(0, entry.name.size() - 5);
        if (project_name_ok(name)) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    std::string failures;
    for (const std::string &name : names) {
        auto project = load_overlay_project(cfg, name);
        if (!project) {
            continue;
        }
        if (project->kind != kOverlayKind) {
            continue;
        }
        auto lock = acquire_up_lock(cfg, name, "reclaiming overlay archives");
        if (!lock) {
            if (lock.error().errno_value == ETIMEDOUT) {
                continue;
            }
            if (!failures.empty()) {
                failures += "; ";
            }
            failures += lock.error().to_string();
            continue;
        }
        if (auto reclaimed = reclaim_overlay_base(cfg, store, name); !reclaimed) {
            if (!failures.empty()) {
                failures += "; ";
            }
            failures += "project " + name + ": reclaim overlay archives: " + reclaimed.error().to_string();
        }
    }
    if (!failures.empty()) {
        return std::unexpected(err_text(EIO, failures));
    }
    return {};
}

std::vector<std::string> overlay_purge_paths(const OverlayConfig &cfg, const OverlayProject &project) {
    const std::string shadow = shadow_root_of(cfg);
    return {
        record_path(cfg, project.name),
        overlay_base_dir(cfg, project.name),
        join_path(cfg.layout.projects, project.name + ".claim"),
        join_path(shadow, project.name + ".shadow.git"),
        join_path(shadow, project.name + ".shadow.git.lock"),
        join_path(directory_of(join_path(shadow, project.name + ".shadow.git")), project.name),
    };
}

std::expected<void, IoError> overlay_reseed(const OverlayConfig &cfg, const OverlayProject &project,
                                            const OverlaySeedFn &seed) {
    auto versions = load_overlay_versions(cfg, project.name);
    if (!versions) {
        return std::unexpected(versions.error());
    }
    auto pinned = overlay_pinned(cfg, project.name);
    const bool pins_failed = !pinned.has_value();
    if (pins_failed) {
        std::cerr << "overlay recovery: restoring all registered versions because folder pins could not be read"
                  << " project=" << project.name << " error=" << pinned.error().to_string() << "\n";
    }
    const OverlayVersion *cur = versions->current();
    for (const OverlayVersion &version : versions->versions) {
        if (!pins_failed && !pinned->contains(version.key) && (cur == nullptr || version.key != cur->key)) {
            continue;
        }
        const std::string tar = overlay_tar_path(cfg, project.name, version.n);
        auto exists = ovl::sys::stdfs::metadata(tar);
        if (!exists) {
            return std::unexpected(err_text(exists.error(), "project " + project.name + ": re-seed version " +
                                                                std::to_string(version.n) + ": its tar " + tar + ": " +
                                                                IoError{exists.error()}.to_string()));
        }
        if (auto seeded = seed(project, version.key, version.n, version.sha256); !seeded) {
            return seeded;
        }
    }
    return {};
}

std::string lease_path(const Layout &layout, std::string_view name) {
    std::string key(name);
    (void)managed_lease_key(name, key);
    return join_path(join_path(layout.state, "leases"), key + ".lease");
}

void finish_archives(const Layout &layout) {
    const std::string dir = archive_dir(layout);
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        return;
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        if (!entry.name.ends_with(".json")) {
            continue;
        }
        const std::string id = entry.name.substr(0, entry.name.size() - 5);
        const std::string lease = lease_path(layout, id);
        auto opened = ovl::sys::stdfs::open(lease, O_RDWR, 0);
        ovl::sys::UniqueFd held;
        if (!opened) {
            if (opened.error() != ENOENT) {
                continue;
            }
        } else {
            auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0},
                                      "archive lease", lease);
            if (!locked) {
                continue;
            }
            held = std::move(*opened);
        }
        auto bytes = ovl::sys::stdfs::read_to_string(entry.path);
        std::string partial;
        bool ok = false;
        if (bytes) {
            auto parsed = ws::json::parse(*bytes);
            if (parsed && parsed->is_object()) {
                if (const ws::json::Value *field = parsed->field("partial");
                    field != nullptr && field->kind() == ws::json::Value::Kind::String) {
                    partial = field->str();
                    const std::string suffix = ".partial-" + id;
                    ok = partial.starts_with('/') && partial.ends_with(suffix);
                }
            }
        }
        if (!ok) {
            std::cerr << "archive journal unreadable; left for the operator path=" << entry.path << "\n";
            continue;
        }
        if (auto removed = ovl::sys::stdfs::remove_file(partial); !removed && removed.error() != ENOENT) {
            std::cerr << "archive: remove partial failed; the next recovery pass retries path=" << partial
                      << " error=" << IoError{removed.error()}.to_string() << "\n";
            continue;
        }
        (void)ovl::sys::stdfs::remove_file(entry.path);
        std::cerr << "killed archive's partial removed path=" << partial << "\n";
    }
}

UpLock::~UpLock() {
    if (!marker_.empty()) {
        (void)ovl::sys::stdfs::remove_file(marker_);
    }
}

UpLock::UpLock(UpLock &&other) noexcept : fd_(std::move(other.fd_)), marker_(std::move(other.marker_)) {
    other.marker_.clear();
}

UpLock &UpLock::operator=(UpLock &&other) noexcept {
    if (this != &other) {
        if (!marker_.empty()) {
            (void)ovl::sys::stdfs::remove_file(marker_);
        }
        fd_ = std::move(other.fd_);
        marker_ = std::move(other.marker_);
        other.marker_.clear();
    }
    return *this;
}

std::expected<UpLock, IoError> acquire_up_lock_within(const OverlayConfig &cfg, std::string_view name,
                                                      std::string_view what, std::chrono::milliseconds timeout) {
    auto opened = lock_file(cfg, std::string("project-") + std::string(name) + ".up.lock",
                            std::string("project ") + std::string(name), timeout);
    if (!opened) {
        if (opened.error().errno_value != ETIMEDOUT) {
            return std::unexpected(opened.error());
        }
        const std::string marker = join_path(join_path(cfg.layout.state, "runtime"), std::string(name) + ".up.json");
        auto bytes = ovl::sys::stdfs::read_to_string(marker);
        if (bytes) {
            auto parsed = ws::json::parse(*bytes);
            if (parsed && parsed->is_object()) {
                const ws::json::Value *held_what = parsed->field("what");
                const ws::json::Value *pid = parsed->field("pid");
                const ws::json::Value *since = parsed->field("since");
                if (held_what != nullptr && held_what->kind() == ws::json::Value::Kind::String && pid != nullptr &&
                    pid->kind() == ws::json::Value::Kind::Int && since != nullptr &&
                    since->kind() == ws::json::Value::Kind::String) {
                    return std::unexpected(err_text(ETIMEDOUT, "project " + std::string(name) + ": " + held_what->str() +
                                                                  " since " + since->str() + " (pid " +
                                                                  std::to_string(pid->integer()) +
                                                                  "); retry when it is done"));
                }
            }
        }
        return std::unexpected(err_text(ETIMEDOUT, "project " + std::string(name) +
                                                      ": another up, down or restore is running (" +
                                                      opened.error().to_string() + "); retry when it is done"));
    }
    const std::string runtime = join_path(cfg.layout.state, "runtime");
    if (auto made = mkdir_all_0700(runtime); !made) {
        return std::unexpected(made.error());
    }
    const std::string marker = join_path(runtime, std::string(name) + ".up.json");
    const ws::json::Value body = ws::json::Value::object({
        {"pid", ws::json::Value::integer(ws::sysx::get_pid())},
        {"since", ws::json::Value::string(utc_rfc3339())},
        {"what", ws::json::Value::string(std::string(what))},
    });
    if (auto wrote = atomic_write(marker, with_newline(body.dump())); !wrote) {
        return std::unexpected(wrote.error());
    }
    UpLock hold;
    hold.fd_ = std::move(*opened);
    hold.marker_ = marker;
    return hold;
}

std::expected<UpLock, IoError> acquire_up_lock(const OverlayConfig &cfg, std::string_view name,
                                               std::string_view what) {
    return acquire_up_lock_within(cfg, name, what, std::chrono::milliseconds{0});
}

std::expected<OverlayUpResult, IoError> overlay_up(const OverlayConfig &cfg, int file_fd, int tar_fd,
                                                   int64_t declared, std::string_view hash, const OverlaySeedFn &seed) {
    ovl::sys::UniqueFd file_owned(file_fd);
    ovl::sys::UniqueFd tar_owned(tar_fd);
    if (cfg.layout.projects.empty()) {
        return std::unexpected(err_text(EINVAL, "config has no projects directory"));
    }
    auto file_bytes = read_all_fd(file_owned.as_raw_fd(), kMaxRequest + 1);
    file_owned.reset();
    if (!file_bytes) {
        return std::unexpected(err_text(file_bytes.error().errno_value, "up: read the project file: " + file_bytes.error().to_string()));
    }
    if (static_cast<int64_t>(file_bytes->size()) > kMaxRequest) {
        return std::unexpected(err_text(EINVAL, "up: project file larger than " + std::to_string(kMaxRequest) + " bytes"));
    }
    auto spec = parse_project_file(*file_bytes);
    if (!spec) {
        return std::unexpected(spec.error());
    }
    if (auto declared_ok = validate_overlay_declaration(declared, hash); !declared_ok) {
        return std::unexpected(declared_ok.error());
    }
    auto stage = stage_overlay_archive(cfg, declared, kOverlayArchiveByteLimit, kOverlayArchiveEntryLimit);
    if (!stage) {
        return std::unexpected(stage.error());
    }
    const std::string stage_path = stage->path;
    struct StageCleanup {
        std::string path;
        ~StageCleanup() {
            if (!path.empty()) {
                (void)ovl::sys::stdfs::remove_file(path);
            }
        }
    } cleanup{stage_path};
    if (auto received = receive_overlay_tar(cfg, tar_owned.as_raw_fd(), declared, hash, stage->fd.as_raw_fd());
        !received) {
        tar_owned.reset();
        return std::unexpected(received.error());
    }
    tar_owned.reset();
    if (auto members = validate_overlay_tar(stage_path); !members) {
        return std::unexpected(members.error());
    }
    auto up = acquire_up_lock_within(cfg, spec->project, "bringing up", cfg.lock_timeout);
    if (!up) {
        return std::unexpected(up.error());
    }
    const std::string purge = purge_journal_path(cfg.layout, spec->project);
    if (ovl::sys::stdfs::path_exists(purge)) {
        return std::unexpected(err_text(EBUSY, "project " + spec->project +
                                                   ": a purge journal is recorded and this slice does not run it"));
    }
    auto state = lock_file(cfg, "project-" + spec->project + ".lock", "project " + spec->project + " state");
    if (!state) {
        return std::unexpected(state.error());
    }
    auto old = load_overlay_project(cfg, spec->project);
    const bool absent = !old && old.error().errno_value == ENOENT;
    if (!old && !absent) {
        return std::unexpected(err_text(old.error().errno_value, "project " + spec->project + ": read its record: " +
                                                                     old.error().to_string()));
    }
    if (old && !old->kind.empty() && old->kind != kOverlayKind) {
        return std::unexpected(err_text(EINVAL, "project " + spec->project + " is a " + old->kind +
                                                    " base; up -kind overlay does not convert a base of another kind"));
    }
    auto versions = load_overlay_versions(cfg, spec->project);
    if (!versions) {
        return std::unexpected(versions.error());
    }
    const NextVersion next = next_overlay_version(*versions, hash);
    const std::string sha = lower_ascii(hash);
    if (next.noop) {
        OverlayUpResult result;
        result.noop = true;
        result.version = next.n;
        result.sha256 = sha;
        result.message = "project " + spec->project + " is up to date (version " + std::to_string(next.n) +
                         ", sha256 " + std::string(hash) + ")";
        return result;
    }
    if (next.n <= 0) {
        return std::unexpected(err_text(ERANGE, "project " + spec->project + ": overlay version number exhausted"));
    }
    OverlayProject project;
    project.name = spec->project;
    project.file = *file_bytes;
    project.epoch = old ? old->epoch : 1;
    project.owner = old ? old->owner : 0;
    project.down = false;
    project.kind = std::string(kOverlayKind);
    project.path = spec->path;
    const std::string key = overlay_version_key(project.name, project.epoch, next.n);
    const std::string lease = lease_path(cfg.layout, key);
    if (auto made = mkdir_all_0700(directory_of(lease)); !made) {
        return std::unexpected(made.error());
    }
    auto pin = lock_verified(lease, LockMode::Shared, cfg.lock_timeout, "lease " + key);
    if (!pin) {
        return std::unexpected(err_text(pin.error().errno_value, "pin overlay version \"" + key +
                                                                     "\" until publication: " + pin.error().to_string()));
    }
    const std::string tar = overlay_tar_path(cfg, project.name, next.n);
    if (auto prepared = prepare_path(spec->path); !prepared) {
        return std::unexpected(prepared.error());
    }
    if (auto saved = save_project(cfg, project); !saved) {
        return std::unexpected(saved.error());
    }
    WS_KILL_POINT("overlay-record");
    if (auto published = publish_overlay_archive(cfg, project.name, stage_path, tar); !published) {
        return std::unexpected(published.error());
    }
    cleanup.path.clear();
    WS_KILL_POINT("overlay-tar");
    if (!seed) {
        (void)ovl::sys::stdfs::remove_file(tar);
        return std::unexpected(err_text(EINVAL, "overlay up: no seed function"));
    }
    if (auto seeded = seed(project, key, next.n, sha); !seeded) {
        (void)ovl::sys::stdfs::remove_file(tar);
        (void)ovl::sys::stdfs::remove_file(overlay_seeded_path(cfg, project.name, next.n));
        if (old) {
            if (auto restored = save_project(cfg, *old); !restored) {
                return std::unexpected(err_text(seeded.error().errno_value, seeded.error().to_string() +
                                                                                "; and the previous record could not be restored: " +
                                                                                restored.error().to_string()));
            }
        } else if (auto removed = ovl::sys::stdfs::remove_file(record_path(cfg, project.name));
                   !removed && removed.error() != ENOENT) {
            return std::unexpected(err_text(seeded.error().errno_value, seeded.error().to_string() +
                                                                            "; and the record of this attempt could not be removed: " +
                                                                            IoError{removed.error()}.to_string()));
        }
        return std::unexpected(seeded.error());
    }
    if (auto marked = atomic_write(overlay_seeded_path(cfg, project.name, next.n), sha + "\n"); !marked) {
        return std::unexpected(marked.error());
    }
    WS_KILL_POINT("overlay-seeded");
    versions->versions_null = false;
    versions->versions.push_back(OverlayVersion{next.n, key, sha, declared});
    if (auto saved = save_overlay_versions(cfg, project.name, *versions); !saved) {
        return std::unexpected(saved.error());
    }
    WS_KILL_POINT("overlay-version");
    OverlayUpResult result;
    result.version = next.n;
    result.sha256 = sha;
    result.message = "project " + project.name + " is up (version " + std::to_string(next.n) + ", sha256 " + sha + ")";
    return result;
}

} // namespace ws

