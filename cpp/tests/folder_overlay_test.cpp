// SPDX-License-Identifier: GPL-2.0-or-later
//
// Differential goldens of the overlay primitives (folder_overlay_diff_test.go
// TestOverlayPrimitivesMatchRecorded). The recorded trees are the oracle:
// mode, content, symlink target and whiteout representation, under umask
// 0022 and 0077. The Python recording masked a copied-up directory with the
// umask; the Go copy-up (f890ac1) preserves the lower mode, and this test
// applies the same one-line adjustment the Go test applies before comparing.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "core/folder_overlay.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#ifndef WS_OVERLAY_GOLDENS
#error "WS_OVERLAY_GOLDENS: tests/engine/testdata/overlay"
#endif

namespace {
namespace fs = std::filesystem;

std::string go_mode(mode_t mode) {
    uint32_t bits = mode & 0777;
    switch (mode & S_IFMT) {
    case S_IFDIR:
        bits |= 1u << 31;
        break;
    case S_IFLNK:
        bits |= 1u << 27;
        break;
    case S_IFBLK:
        bits |= 1u << 26;
        break;
    case S_IFCHR:
        bits |= (1u << 26) | (1u << 21);
        break;
    case S_IFIFO:
        bits |= 1u << 25;
        break;
    case S_IFSOCK:
        bits |= 1u << 24;
        break;
    default:
        break;
    }
    if ((mode & S_ISUID) != 0) {
        bits |= 1u << 23;
    }
    if ((mode & S_ISGID) != 0) {
        bits |= 1u << 22;
    }
    if ((mode & S_ISVTX) != 0) {
        bits |= 1u << 20;
    }
    std::ostringstream out;
    out << std::oct << bits;
    return out.str();
}

void write_file(const fs::path &path, std::string_view data, mode_t mode) {
    fs::create_directories(path.parent_path());
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    ASSERT_GE(fd, 0) << path;
    ASSERT_EQ(::write(fd, data.data(), data.size()), static_cast<ssize_t>(data.size()));
    ::close(fd);
}

ws::FolderRecord undelete_record(const std::string &root, std::vector<std::string> paths) {
    ws::FolderRecord record;
    record.store = root + "/store";
    record.pending = ws::FolderPending{"undelete", std::move(paths), {}, {}, {}};
    fs::create_directories(record.store + "/upper");
    fs::create_directories(record.store + "/trash");
    return record;
}

struct Fixture {
    std::string upper;
    std::vector<std::string> lowers;
    std::string gitdir;
    std::string scratch;
};

Fixture make_fixture(const std::string &root, int seed) {
    Fixture f;
    f.upper = root + "/upper";
    f.gitdir = root + "/git";
    f.scratch = root + "/scratch";
    f.lowers = {root + "/l0", root + "/l1"};
    if (seed % 2 == 0) {
        f.lowers.push_back(root + "/l2");
    }
    for (const std::string &dir : {f.upper, f.gitdir, f.scratch}) {
        fs::create_directories(dir);
    }
    for (const std::string &lower : f.lowers) {
        fs::create_directories(lower);
    }
    fs::create_directories(f.gitdir + "/modules/sub");
    write_file(f.lowers.back() + "/base", "bottom", 0644);
    write_file(f.lowers[0] + "/top", "top", 0755);
    write_file(f.lowers[0] + "/dir/keep", "keep", 0644);
    write_file(f.lowers[0] + "/copy/file", "copy", 0640);
    if (::chmod((f.lowers[0] + "/copy").c_str(), 0750) != 0 ||
        ::symlink("base", (f.lowers[0] + "/lowerlink").c_str()) != 0) {
        ADD_FAILURE() << "fixture lower setup failed: " << std::strerror(errno);
    }
    write_file(f.upper + "/.wh.gone", "", 0600);
    write_file(f.lowers[0] + "/gone", "hidden", 0644);
    fs::create_directories(f.upper + "/opaque");
    write_file(f.upper + "/opaque/.wh..wh..opq", "", 0600);
    write_file(f.lowers[0] + "/opaque/hidden", "x", 0644);
    write_file(f.upper + "/sub/.git", "gitdir: client-controlled\n", 0644);
    write_file(f.upper + "/build/cache/.git", "nested", 0644);
    write_file(f.gitdir + "/modules/sub/HEAD", "head\n", 0644);
    write_file(f.upper + "/same", "same", 0755);
    write_file(f.lowers[0] + "/same", "same", 0755);
    if (::link((f.upper + "/same").c_str(), (f.upper + "/hard").c_str()) != 0 ||
        ::symlink("nowhere", (f.upper + "/link").c_str()) != 0) {
        ADD_FAILURE() << "fixture upper links failed: " << std::strerror(errno);
    }
    return f;
}

std::vector<std::string> digest(const std::string &root) {
    std::vector<std::string> out;
    for (const auto &entry : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied)) {
        const std::string path = entry.path().string();
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            continue;
        }
        std::string rel = path.substr(root.size());
        if (!rel.empty() && rel.front() == '/') {
            rel.erase(rel.begin());
        }
        std::string line = rel + "|" + go_mode(st.st_mode);
        if (S_ISLNK(st.st_mode)) {
            char buf[4096];
            const ssize_t n = ::readlink(path.c_str(), buf, sizeof buf);
            line += "|->";
            if (n > 0) {
                line.append(buf, static_cast<std::size_t>(n));
            }
        } else if (S_ISREG(st.st_mode)) {
            std::ifstream in(path, std::ios::binary);
            std::ostringstream body;
            body << in.rdbuf();
            line += "|" + body.str();
        }
        const std::string token = root;
        for (std::size_t at = 0; (at = line.find(token, at)) != std::string::npos;) {
            line.replace(at, token.size(), "$ROOT");
            at += 5;
        }
        out.push_back(line);
    }
    std::sort(out.begin(), out.end());
    return out;
}

TEST(FolderOverlay, PrimitivesMatchRecorded) {
    int files = 0;
    for (const auto &entry : fs::directory_iterator(WS_OVERLAY_GOLDENS)) {
        if (entry.path().extension() != ".json") {
            continue;
        }
        ++files;
        const std::string text = ws::test::read_file(entry.path().string());
        auto parsed = ws::json::parse(text);
        ASSERT_TRUE(parsed) << parsed.error();
        const ws::json::Value *ops = parsed->field("ops");
        const ws::json::Value *umask_field = parsed->field("umask");
        const ws::json::Value *seed_field = parsed->field("seed");
        ASSERT_NE(ops, nullptr);
        ASSERT_NE(umask_field, nullptr);
        ASSERT_NE(seed_field, nullptr);
        const int umask_value = static_cast<int>(umask_field->integer());
        const int seed = static_cast<int>(seed_field->integer());
        SCOPED_TRACE(entry.path().filename().string());

        const mode_t previous = ::umask(static_cast<mode_t>(umask_value));
        ws::test::TempDir dir;
        const std::string root = dir("a");
        fs::create_directories(root);
        const Fixture fixture = make_fixture(root, seed);
        struct Op {
            std::string name;
            std::function<std::expected<ws::json::Value, ws::IoError>()> run;
        };
        std::vector<Op> sequence = {
            {"lookup", [&] { auto r = ws::lower_shown(fixture.upper, fixture.lowers, "base");
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::string(r->empty() ? "" : fs::path(*r).filename().string())); }},
            {"lookup", [&] { auto r = ws::lower_shown(fixture.upper, fixture.lowers, "gone");
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::string(r->empty() ? "" : fs::path(*r).filename().string())); }},
            {"lookup", [&] { auto r = ws::lower_shown(fixture.upper, fixture.lowers, "opaque/hidden");
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::string(r->empty() ? "" : fs::path(*r).filename().string())); }},
            {"put", [&] { auto r = ws::overlay_put(fixture.upper, fixture.lowers, "copy/new", "file", "new", 0644, false);
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::null()); }},
            {"put", [&] { auto r = ws::overlay_put(fixture.upper, fixture.lowers, "missing/child", "file", "made", 0600, false);
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::null()); }},
            {"put", [&] { auto r = ws::overlay_put(fixture.upper, fixture.lowers, "base", "absent", "", 0, false);
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::null()); }},
            {"chmod", [&] { auto r = ws::chmod_shown(fixture.upper, fixture.lowers, "top", 0600);
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::null()); }},
            {"check", [&] { auto r = ws::check_puts(fixture.upper, {{"link/x", false}});
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::null()); }},
            {"same", [&] { auto r = ws::same_as_lower(fixture.upper, "same", fixture.lowers[0]);
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::boolean(*r)); }},
            {"mask", [&] { auto r = ws::overlay_gitfile_mask(fixture.upper, fixture.gitdir, fixture.scratch, {"build"});
                if (!r) return std::expected<ws::json::Value, ws::IoError>(std::unexpected(r.error()));
                return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::boolean(!r->empty())); }},
            {"nosym", [&] { return std::expected<ws::json::Value, ws::IoError>(ws::json::Value::strings(ws::no_sym_follow("/view"))); }},
        };
        ASSERT_EQ(sequence.size(), ops->array().size());
        for (std::size_t i = 0; i < sequence.size(); ++i) {
            const ws::json::Value &want = ops->array()[i];
            SCOPED_TRACE(std::to_string(i) + " " + sequence[i].name);
            auto got = sequence[i].run();
            const std::string want_error = want.field("error") ? want.field("error")->str() : "";
            if (!got) {
                EXPECT_EQ(ws::overlay_error_class(got.error()), want_error) << got.error().to_string();
            } else {
                EXPECT_EQ(std::string(), want_error);
                std::string want_result = "null";
                if (want.field("result") != nullptr) {
                    want_result = want.field("result")->dump();
                }
                if (want_error.empty()) {
                    EXPECT_EQ(got->dump(), want_result);
                }
            }
            std::vector<std::string> want_digest;
            if (const ws::json::Value *listed = want.field("digest")) {
                for (const ws::json::Value &item : listed->array()) {
                    std::string line = item.str();
                    if (umask_value == 0077 && line == "upper/copy|20000000700") {
                        line = "upper/copy|20000000750";
                    }
                    want_digest.push_back(line);
                }
            }
            EXPECT_EQ(digest(root), want_digest);
        }
        ::umask(previous);
    }
    EXPECT_EQ(files, 6);
}

TEST(FolderUndelete, RestoresFileDirectoryCollisionAndMissingAsGo) {
    ws::test::TempDir temp;
    const std::string root = temp("undelete");
    auto record = undelete_record(root, {"file", "dir/child", "collision", "missing"});
    write_file(record.store + "/trash/10-1/file", "restored", 0640);
    write_file(record.store + "/trash/10-1/dir/child", "nested", 0600);
    write_file(record.store + "/trash/10-1/collision", "old", 0644);
    write_file(record.store + "/trash/9-1/file", "older", 0644);
    write_file(record.store + "/upper/collision", "current", 0644);
    auto got = ws::folder_undelete(record);
    ASSERT_TRUE(got) << got.error().to_string();
    EXPECT_EQ(*got, "{\"exists\":[\"collision\"],\"not_in_trash\":[\"missing\"],\"restored\":[\"dir/child\",\"file\"]}\n");
    EXPECT_EQ(ws::test::read_file(record.store + "/upper/file"), "restored");
    EXPECT_EQ(ws::test::read_file(record.store + "/upper/dir/child"), "nested");
    EXPECT_EQ(ws::test::read_file(record.store + "/upper/collision"), "current");
}

TEST(FolderUndelete, RefusesSymlinkPathAsGo) {
    ws::test::TempDir temp;
    const std::string root = temp("unsafe");
    auto record = undelete_record(root, {"escape/file"});
    write_file(record.store + "/trash/10-1/escape/file", "restored", 0644);
    ASSERT_EQ(::symlink("/", (record.store + "/upper/escape").c_str()), 0);
    auto got = ws::folder_undelete(record);
    ASSERT_FALSE(got);
    EXPECT_EQ(ws::overlay_error_class(got.error()), "refused");
    EXPECT_FALSE(fs::exists("/file"));
}

TEST(FolderUndelete, ReportsNothingToUndeleteAsGo) {
    ws::test::TempDir temp;
    auto record = undelete_record(temp("empty"), {"missing"});
    auto got = ws::folder_undelete(record);
    ASSERT_TRUE(got) << got.error().to_string();
    EXPECT_EQ(*got, "{\"exists\":[],\"not_in_trash\":[\"missing\"],\"restored\":[]}\n");
}

} // namespace
