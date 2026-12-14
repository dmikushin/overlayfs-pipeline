// SPDX-License-Identifier: GPL-2.0-or-later
//
// Behaviour of internal/engine/overlay_base_test.go that this slice owns.
// Snapshot extract and planSweep are not here: the seed callback and a
// Snapshotter stand in for them. Isolation exposes are not this slice.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <expected>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "core/journal.hpp"
#include "core/overlay_base.hpp"
#include "core/project.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR"
#endif

namespace {

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << path;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const std::size_t nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

ws::OverlayConfig config_of(const std::string &root) {
    ws::OverlayConfig cfg;
    cfg.layout.root = root + "/root";
    cfg.layout.state = root + "/state";
    cfg.layout.projects = root + "/projects";
    // Go's overlayBaseTestConfig allows every path under dir: overlay_up now
    // parses through the landed parser, which enforces project_paths.
    cfg.project_paths = {root};
    cfg.request_timeout = std::chrono::seconds{5};
    cfg.lock_timeout = std::chrono::seconds{5};
    for (const std::string &dir : {cfg.layout.root, cfg.layout.state, cfg.layout.projects, root + "/paths"}) {
        std::filesystem::create_directories(dir);
    }
    return cfg;
}

void write_file(const std::string &path, std::string_view bytes) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(out.good()) << path;
}

int pipe_of(std::string_view body) {
    int fds[2] = {-1, -1};
    EXPECT_EQ(::pipe(fds), 0);
    std::size_t off = 0;
    while (off < body.size()) {
        const ssize_t n = ::write(fds[1], body.data() + off, body.size() - off);
        EXPECT_GT(n, 0);
        off += static_cast<std::size_t>(n);
    }
    ::close(fds[1]);
    return fds[0];
}

std::string ustar_octal(uint64_t value, std::size_t width) {
    std::string out(width, '\0');
    for (std::size_t i = width - 1; i > 0; --i) {
        out[i - 1] = static_cast<char>('0' + (value & 7));
        value >>= 3;
    }
    return out;
}

void put(char *dst, std::size_t n, std::string_view text) {
    std::memset(dst, 0, n);
    std::memcpy(dst, text.data(), std::min(n, text.size()));
}

std::string ustar(const std::vector<std::tuple<std::string, char, std::string>> &members) {
    std::string out;
    for (const auto & [name, typeflag, body] : members) {
        char header[512];
        std::memset(header, 0, sizeof header);
        put(header, 100, name);
        put(header + 100, 8, ustar_octal(typeflag == '5' ? 0755 : 0644, 8));
        put(header + 108, 8, ustar_octal(0, 8));
        put(header + 116, 8, ustar_octal(0, 8));
        put(header + 124, 12, ustar_octal(body.size(), 12));
        put(header + 136, 12, ustar_octal(0, 12));
        std::memset(header + 148, ' ', 8);
        header[156] = typeflag;
        std::memcpy(header + 257, "ustar\0", 6);
        std::memcpy(header + 263, "00", 2);
        unsigned sum = 0;
        for (unsigned char c : header) {
            sum += c;
        }
        std::snprintf(header + 148, 8, "%06o", sum);
        header[154] = '\0';
        header[155] = ' ';
        out.append(header, 512);
        out.append(body);
        out.append((512 - (body.size() % 512)) % 512, '\0');
    }
    out.append(1024, '\0');
    return out;
}

class MissingStore : public ws::Snapshotter {
public:
    std::expected<ws::SnapshotView, ws::IoError> stat(std::string_view) override {
        return std::unexpected(ws::IoError{ENOENT, "snapshot: not found"});
    }
};

class PresentStore : public ws::Snapshotter {
public:
    explicit PresentStore(std::string key) : key_(std::move(key)) {}
    std::expected<ws::SnapshotView, ws::IoError> stat(std::string_view key) override {
        if (key == key_) {
            return ws::SnapshotView{std::string(key), std::string(ws::kSnapshotCommitted)};
        }
        return std::unexpected(ws::IoError{ENOENT, "snapshot: not found"});
    }

private:
    std::string key_;
};

} // namespace

TEST(OverlayBase, VersionsGoldenMatchesSave) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back(
        {1, "demo.1.dir-1", "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1", 4096});
    versions.versions.push_back(
        {2, "demo.1.dir-2", "b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2", 8192});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "demo", versions).has_value());
    EXPECT_EQ(ws::test::read_file(ws::overlay_versions_path(cfg, "demo")), golden_body("overlay-versions"));
    auto loaded = ws::load_overlay_versions(cfg, "demo");
    ASSERT_TRUE(loaded.has_value()) << loaded.error().to_string();
    ASSERT_NE(loaded->current(), nullptr);
    EXPECT_EQ(loaded->current()->n, 2);
}

TEST(OverlayBase, ArchiveJournalGoldenStillTheWriter) {
    ws::test::TempDir dir;
    const std::string corpus = dir.path();
    ws::Layout layout;
    layout.root = corpus + "/root";
    layout.state = corpus + "/state";
    layout.projects = corpus + "/projects";
    const std::string partial = corpus + "/root/out.tar.partial-sample";
    ASSERT_TRUE(ws::write_archive_journal(layout, "sample", partial).has_value());
    const std::string want = [&] {
        std::string body = golden_body("archive-journal");
        std::string out;
        std::string_view from = "/corpus";
        std::size_t i = 0;
        while (i < body.size()) {
            const std::size_t at = body.find(from, i);
            if (at == std::string::npos) {
                out.append(body.substr(i));
                break;
            }
            out.append(body.substr(i, at - i));
            out.append(corpus);
            i = at + from.size();
        }
        return out;
    }();
    EXPECT_EQ(ws::test::read_file(ws::archive_journal_path(layout, "sample")), want);
}

TEST(OverlayBase, EmptyVersionsAreNullNotAnArray) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", {}).has_value());
    const std::string text = ws::test::read_file(ws::overlay_versions_path(cfg, "ov"));
    EXPECT_NE(text.find("\"versions\": null"), std::string::npos) << text;
    auto missing = ws::load_overlay_versions(cfg, "absent");
    ASSERT_TRUE(missing.has_value());
    EXPECT_TRUE(missing->versions.empty());
    write_file(ws::overlay_versions_path(cfg, "bad"), "{\n");
    auto bad = ws::load_overlay_versions(cfg, "bad");
    ASSERT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().to_string().find("versions.json"), std::string::npos) << bad.error().to_string();
}

TEST(OverlayBase, VersionKeyAndNextNumber) {
    EXPECT_EQ(ws::overlay_version_key("ov", 1, 2), "ov.1.dir-2");
    ws::OverlayVersions empty;
    auto first = ws::next_overlay_version(empty, std::string(64, 'a'));
    EXPECT_EQ(first.n, 1);
    EXPECT_FALSE(first.noop);
    empty.versions_null = false;
    empty.versions.push_back({1, "ov.1.dir-1", std::string(64, 'a'), 1});
    auto same = ws::next_overlay_version(empty, std::string(64, 'A'));
    EXPECT_EQ(same.n, 1);
    EXPECT_TRUE(same.noop);
    auto next = ws::next_overlay_version(empty, std::string(64, 'b'));
    EXPECT_EQ(next.n, 2);
    EXPECT_FALSE(next.noop);
}

TEST(OverlayBase, SeededMarkerIsTheProof) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    std::string hex;
    for (int i = 0; i < 32; ++i) {
        hex += "ab";
    }
    EXPECT_FALSE(ws::overlay_seeded_from(cfg, "ov", 1, hex));
    write_file(ws::overlay_seeded_path(cfg, "ov", 1), std::string(64, 'c') + "\n");
    EXPECT_FALSE(ws::overlay_seeded_from(cfg, "ov", 1, hex));
    std::string upper = hex;
    for (char &c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    write_file(ws::overlay_seeded_path(cfg, "ov", 1), upper + "\n");
    EXPECT_TRUE(ws::overlay_seeded_from(cfg, "ov", 1, hex));
}

TEST(OverlayBase, Sha256EmptyAndAbc) {
    // Checked against Python hashlib before this assertion was written into the
    // test. A wrong implementation fails here, not only in the receive cases.
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string body = "abc";
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], body.data(), body.size()), static_cast<ssize_t>(body.size()));
    ::close(fds[1]);
    const std::string dst = dir("out");
    const int out = ::open(dst.c_str(), O_CREAT | O_RDWR, 0600);
    ASSERT_GE(out, 0);
    const std::string sha = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    auto got = ws::receive_overlay_tar(cfg, fds[0], 3, sha, out);
    ::close(fds[0]);
    ::close(out);
    ASSERT_TRUE(got.has_value()) << got.error().to_string();
    EXPECT_EQ(ws::test::read_file(dst), body);
}

TEST(OverlayBase, TarReceiveRefusals) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string body = "a tar of a quiescent directory\n";
    const std::string good = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    // The good hash is not body's hash. The complete case computes the real one
    // by accepting only when we pass the digest receive prints back on mismatch.
    int probe[2];
    ASSERT_EQ(::pipe(probe), 0);
    ASSERT_EQ(::write(probe[1], body.data(), body.size()), static_cast<ssize_t>(body.size()));
    ::close(probe[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto mismatch = ws::receive_overlay_tar(cfg, probe[0], static_cast<int64_t>(body.size()), good, sink);
    ::close(probe[0]);
    ::close(sink);
    ASSERT_FALSE(mismatch.has_value());
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const auto at = mismatch.error().to_string().find(prefix);
    ASSERT_NE(at, std::string::npos) << mismatch.error().to_string();
    const std::string real = mismatch.error().to_string().substr(at + prefix.size(), 64);

    struct Case {
        const char *name;
        int64_t declared;
        std::string sha;
        std::string body;
        const char *want;
    };
    const std::vector<Case> cases = {
        {"complete", static_cast<int64_t>(body.size()), real, body, ""},
        {"truncated", static_cast<int64_t>(body.size()) + 10, real, body, "truncated"},
        {"longer than declared", static_cast<int64_t>(body.size()) - 5, real, body, "longer than"},
        {"wrong hash", static_cast<int64_t>(body.size()), std::string(64, '0'), body, "sha256"},
        {"no declaration", 0, real, body, "must declare"},
        {"short hash", static_cast<int64_t>(body.size()), "abc", body, "must declare"},
    };
    for (const Case &c : cases) {
        const int fd = pipe_of(c.body);
        const std::string path = dir(std::string("tar-") + c.name);
        const int out = ::open(path.c_str(), O_CREAT | O_RDWR, 0600);
        ASSERT_GE(out, 0) << c.name;
        auto err = ws::receive_overlay_tar(cfg, fd, c.declared, c.sha, out);
        ::close(fd);
        ::close(out);
        if (c.want[0] == '\0') {
            EXPECT_TRUE(err.has_value()) << c.name << " " << (err ? "" : err.error().to_string());
        } else {
            ASSERT_FALSE(err.has_value()) << c.name;
            EXPECT_NE(err.error().to_string().find(c.want), std::string::npos)
                << c.name << " " << err.error().to_string();
        }
    }
}

TEST(OverlayBase, ValidateTarMembers) {
    ws::test::TempDir dir;
    const std::string ok = ustar({{"sub/", '5', ""}, {"a.txt", '0', "a.txt"}, {"sub/l", '2', ""}});
    write_file(dir("ok.tar"), ok);
    EXPECT_TRUE(ws::validate_overlay_tar(dir("ok.tar")).has_value());
    write_file(dir("fifo.tar"), ustar({{"pipe", '6', ""}}));
    auto fifo = ws::validate_overlay_tar(dir("fifo.tar"));
    ASSERT_FALSE(fifo.has_value());
    EXPECT_NE(fifo.error().to_string().find("pipe"), std::string::npos) << fifo.error().to_string();
    write_file(dir("abs.tar"), ustar({{"/etc/passwd", '0', "/etc/passwd"}}));
    auto abs = ws::validate_overlay_tar(dir("abs.tar"));
    ASSERT_FALSE(abs.has_value());
    EXPECT_NE(abs.error().to_string().find("leaves the tree"), std::string::npos);
    write_file(dir("up.tar"), ustar({{"../out", '0', "../out"}}));
    auto up = ws::validate_overlay_tar(dir("up.tar"));
    ASSERT_FALSE(up.has_value());
    EXPECT_NE(up.error().to_string().find("leaves the tree"), std::string::npos);
}

TEST(OverlayBase, AdmissionBudgetAndLock) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string base = ws::overlay_base_dir(cfg, "old");
    write_file(base + "/1.tar", "abc");
    write_file(base + "/.incoming-orphan", "de");
    write_file(base + "/1.seeded", "marker");
    EXPECT_TRUE(ws::check_overlay_archive_budget(cfg, 2, 7, 5).has_value());
    auto bytes = ws::check_overlay_archive_budget(cfg, 3, 7, 6);
    ASSERT_FALSE(bytes.has_value());
    EXPECT_NE(bytes.error().to_string().find("byte budget"), std::string::npos) << bytes.error().to_string();
    auto entries = ws::check_overlay_archive_budget(cfg, 2, 7, 4);
    ASSERT_FALSE(entries.has_value());
    EXPECT_NE(entries.error().to_string().find("entry budget"), std::string::npos) << entries.error().to_string();
    auto lock = ws::stage_overlay_archive(cfg, 2, 7, 6);
    ASSERT_TRUE(lock.has_value()) << lock.error().to_string();
    auto second = ws::stage_overlay_archive(cfg, 2, 7, 6);
    if (second) {
        ::close(second->fd.into_raw());
        (void)std::filesystem::remove(second->path);
    }
    EXPECT_FALSE(second.has_value()) << "second admission acquired the archive lock";
    lock->fd.reset();
    (void)std::filesystem::remove(lock->path);
    auto bad = ws::stage_overlay_archive(cfg, 3, 7, 6);
    EXPECT_FALSE(bad.has_value());
    auto retry = ws::stage_overlay_archive(cfg, 2, 7, 6);
    ASSERT_TRUE(retry.has_value()) << retry.error().to_string();
}

TEST(OverlayBase, StageSurvivesAtomicTempSweep) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    auto stage = ws::stage_overlay_archive(cfg, 3, 3, 4);
    ASSERT_TRUE(stage.has_value()) << stage.error().to_string();
    const std::string ordinary = cfg.layout.projects + "/.ordinary-12345678";
    write_file(ordinary, "x");
    const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(stage->path, old);
    std::filesystem::last_write_time(ordinary, old);
    ws::sweep_atomic_temps(cfg.layout, std::chrono::system_clock::now());
    EXPECT_FALSE(std::filesystem::exists(ordinary));
    EXPECT_TRUE(std::filesystem::exists(stage->path)) << "atomic temp sweep removed the active upload";
}

TEST(OverlayBase, ConcurrentAdmission) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    constexpr int kWorkers = 32;
    std::vector<std::string> errors(static_cast<std::size_t>(kWorkers));
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(kWorkers));
    for (int i = 0; i < kWorkers; ++i) {
        threads.emplace_back([&, i] {
            auto stage = ws::stage_overlay_archive(cfg, 1, kWorkers, 2 * kWorkers);
            if (!stage) {
                errors[static_cast<std::size_t>(i)] = stage.error().to_string();
                return;
            }
            std::filesystem::remove(stage->path);
            stage->fd.reset();
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }
    for (const std::string &error : errors) {
        EXPECT_TRUE(error.empty()) << error;
    }
}

TEST(OverlayBase, AbandonedStageIsReapedAndCounted) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    auto first = ws::stage_overlay_archive(cfg, 3, 6, 4);
    ASSERT_TRUE(first.has_value()) << first.error().to_string();
    auto base = ws::acquire_up_lock(cfg, "ov", "testing independent base operations");
    ASSERT_TRUE(base.has_value()) << base.error().to_string();
    base = ws::UpLock{};
    auto second = ws::stage_overlay_archive(cfg, 3, 6, 4);
    ASSERT_TRUE(second.has_value()) << second.error().to_string();
    auto over = ws::stage_overlay_archive(cfg, 1, 6, 6);
    EXPECT_FALSE(over.has_value()) << "active reservations did not count against the byte limit";
    EXPECT_TRUE(std::filesystem::exists(first->path));
    first->fd.reset();
    auto third = ws::stage_overlay_archive(cfg, 3, 6, 4);
    ASSERT_TRUE(third.has_value()) << third.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(first->path)) << "abandoned stage remains";
}

TEST(OverlayBase, ReclaimUnpinnedKeepsCurrentAndPinned) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ws::OverlayProject project;
    project.name = "ov";
    project.epoch = 1;
    project.kind = "overlay";
    project.file = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    write_file(cfg.layout.projects + "/ov.json",
               std::string("{\"file\":\"") + project.file + "\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    // The file text has quotes. Write it through the loader's expected shape
    // by a second exact write after building JSON without embedding raw quotes
    // in the file field. The record above may not parse if the file contains
    // quotes. Rewrite with no quotes in the file body.
    project.file = "version: 1\nproject: ov\npath: /srv/ov\n";
    write_file(cfg.layout.projects + "/ov.json",
               "{\"file\":\"version: 1\\nproject: ov\\npath: /srv/ov\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    for (int n = 1; n <= 3; ++n) {
        versions.versions.push_back({n, ws::overlay_version_key("ov", 1, n), "", 0});
    }
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    for (int n = 1; n <= 4; ++n) {
        write_file(ws::overlay_tar_path(cfg, "ov", n), "abc");
        write_file(ws::overlay_seeded_path(cfg, "ov", n), "marker");
    }
    write_file(ws::folder_state_dir(cfg.layout) + "/f.json",
               "{\"id\":\"f\",\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    auto before = ws::check_overlay_archive_budget(cfg, 3, 9, 20);
    ASSERT_FALSE(before.has_value()) << "fixture unexpectedly fits";
    auto lock = ws::acquire_up_lock(cfg, "ov", "test archive reclamation");
    ASSERT_TRUE(lock.has_value()) << lock.error().to_string();
    MissingStore store;
    ASSERT_TRUE(ws::reclaim_overlay_base(cfg, store, "ov").has_value());
    ASSERT_TRUE(ws::reclaim_overlay_base(cfg, store, "ov").has_value());
    for (int n : {1, 3}) {
        EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", n))) << n;
    }
    for (int n : {2, 4}) {
        EXPECT_FALSE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", n))) << n;
        EXPECT_FALSE(std::filesystem::exists(ws::overlay_seeded_path(cfg, "ov", n))) << n;
    }
    EXPECT_TRUE(ws::check_overlay_archive_budget(cfg, 3, 9, 20).has_value());
    auto loaded = ws::load_overlay_versions(cfg, "ov");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->versions.size(), 2u);
    EXPECT_EQ(loaded->versions[0].n, 1);
    EXPECT_EQ(loaded->versions[1].n, 3);
    EXPECT_EQ(ws::next_overlay_version(*loaded, "new").n, 4);
}

TEST(OverlayBase, ReclaimRefusesUnreadablePinsAndInvalidRows) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    write_file(cfg.layout.projects + "/ov.json",
               "{\"file\":\"version: 1\\nproject: ov\\npath: /srv/ov\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    versions.versions.push_back({2, "ov.1.dir-2", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    write_file(ws::overlay_tar_path(cfg, "ov", 1), "abc");
    write_file(ws::overlay_tar_path(cfg, "ov", 2), "abc");
    write_file(ws::folder_state_dir(cfg.layout) + "/other.json", "{\n");
    auto lock = ws::acquire_up_lock(cfg, "ov", "test archive reclamation");
    ASSERT_TRUE(lock.has_value());
    MissingStore store;
    auto refused = ws::reclaim_overlay_base(cfg, store, "ov");
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 2)));
    std::filesystem::remove(ws::folder_state_dir(cfg.layout) + "/other.json");
    versions.versions[1].key = "not-the-key";
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    auto invalid = ws::reclaim_overlay_base(cfg, store, "ov");
    ASSERT_FALSE(invalid.has_value());
    EXPECT_NE(invalid.error().to_string().find("invalid overlay version"), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
}

TEST(OverlayBase, ReseedRestoresAllWhenPinsFail) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ws::OverlayProject project;
    project.name = "ov";
    project.epoch = 1;
    project.kind = "overlay";
    write_file(cfg.layout.projects + "/ov.json",
               "{\"file\":\"x\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "aa", 1});
    versions.versions.push_back({2, "ov.1.dir-2", "bb", 1});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    write_file(ws::overlay_tar_path(cfg, "ov", 1), tar);
    write_file(ws::overlay_tar_path(cfg, "ov", 2), tar);
    write_file(ws::folder_state_dir(cfg.layout) + "/other.json", "{\n");
    std::vector<std::string> restored;
    auto seed = [&](const ws::OverlayProject &, std::string_view key, int64_t n, std::string_view) {
        if (auto checked = ws::validate_overlay_tar(ws::overlay_tar_path(cfg, "ov", n)); !checked) {
            return std::expected<void, ws::IoError>{std::unexpected(checked.error())};
        }
        restored.emplace_back(key);
        return std::expected<void, ws::IoError>{};
    };
    ASSERT_TRUE(ws::overlay_reseed(cfg, project, seed).has_value());
    ASSERT_EQ(restored.size(), 2u);
    EXPECT_EQ(restored[0], "ov.1.dir-1");
    EXPECT_EQ(restored[1], "ov.1.dir-2");
    std::filesystem::remove(ws::overlay_tar_path(cfg, "ov", 1));
    auto missing = ws::overlay_reseed(cfg, project, seed);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().errno_value, ENOENT) << missing.error().to_string();
    write_file(ws::overlay_versions_path(cfg, "ov"), "{\n");
    auto corrupt = ws::overlay_reseed(cfg, project, seed);
    ASSERT_FALSE(corrupt.has_value());
    EXPECT_NE(corrupt.error().to_string().find("versions.json"), std::string::npos);
}

TEST(OverlayBase, PinsFromRecordsAndJournals) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string folders = ws::folder_state_dir(cfg.layout);
    write_file(folders + "/f1.json",
               "{\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    write_file(folders + "/g1.json", "{\"project\":\"ov\",\"kind\":\"git\",\"generation\":\"ov.1.dir-1\"}\n");
    write_file(folders + "/f2.json",
               "{\"project\":\"other\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    write_file(folders + "/f3.create",
               "{\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-3\"}\n");
    write_file(folders + "/f4.remove",
               "{\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-4\"}\n");
    auto pinned = ws::overlay_pinned(cfg, "ov");
    ASSERT_TRUE(pinned.has_value()) << pinned.error().to_string();
    EXPECT_EQ(pinned->size(), 3u);
    EXPECT_TRUE(pinned->contains("ov.1.dir-1"));
    EXPECT_TRUE(pinned->contains("ov.1.dir-3"));
    EXPECT_TRUE(pinned->contains("ov.1.dir-4"));
}

TEST(OverlayBase, RootsAndGenerationFollowTheStore) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ws::OverlayProject project;
    project.name = "ov";
    project.epoch = 1;
    project.kind = "overlay";
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    versions.versions.push_back({2, "ov.1.dir-2", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    auto none = ws::overlay_generation(cfg, project, {});
    ASSERT_TRUE(none.has_value());
    EXPECT_TRUE(none->empty());
    ws::SnapshotRecords store = {{"ov.1.dir-1", "Committed"}, {"ov.1.dir-2", "Committed"}};
    auto gen = ws::overlay_generation(cfg, project, store);
    ASSERT_TRUE(gen.has_value());
    EXPECT_EQ(*gen, "ov.1.dir-2");
    auto roots = ws::overlay_roots(cfg, project, store);
    ASSERT_TRUE(roots.has_value());
    ASSERT_EQ(roots->size(), 1u);
    EXPECT_EQ(roots->at(0), "ov.1.dir-2");
    write_file(ws::folder_state_dir(cfg.layout) + "/f1.json",
               "{\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    roots = ws::overlay_roots(cfg, project, store);
    ASSERT_TRUE(roots.has_value());
    ASSERT_EQ(roots->size(), 2u);
    EXPECT_EQ(roots->at(0), "ov.1.dir-1");
    EXPECT_EQ(roots->at(1), "ov.1.dir-2");
    std::filesystem::remove(ws::folder_state_dir(cfg.layout) + "/f1.json");
    write_file(ws::folder_state_dir(cfg.layout) + "/bad.json", "{\n");
    roots = ws::overlay_roots(cfg, project, store);
    ASSERT_TRUE(roots.has_value()) << roots.error().to_string();
    EXPECT_EQ(roots->size(), 2u);
    store["flat-ov.1.dir-9"] = "Committed";
    roots = ws::overlay_roots(cfg, project, store);
    ASSERT_TRUE(roots.has_value());
    EXPECT_NE(std::find(roots->begin(), roots->end(), "flat-ov.1.dir-9"), roots->end());
}

TEST(OverlayBase, OversizedDeclarationCreatesNothing) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string path = dir.path() + "/paths/ov";
    const std::string spec = "version: 1\nproject: ov\npath: " + path + "\n";
    auto err = ws::overlay_up(cfg, pipe_of(spec), pipe_of(""), ws::kMaxSpoolBytes + 1, std::string(64, '0'),
                              [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                  return std::expected<void, ws::IoError>{};
                              });
    ASSERT_FALSE(err.has_value());
    EXPECT_NE(err.error().to_string().find("request may carry"), std::string::npos) << err.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(ws::overlay_base_dir(cfg, "ov")));
}

TEST(OverlayBase, UpClosesTarAndReleasesAdmission) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string spec = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    const std::string body = "not a tar\n";
    const int tar = pipe_of(body);
    auto err = ws::overlay_up(cfg, pipe_of(spec), tar, static_cast<int64_t>(body.size()), std::string(64, '0'),
                              [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                  return std::expected<void, ws::IoError>{};
                              });
    ASSERT_FALSE(err.has_value());
    EXPECT_NE(err.error().to_string().find("sha256"), std::string::npos) << err.error().to_string();
    struct stat st {};
    EXPECT_NE(::fstat(tar, &st), 0);
    auto retry = ws::stage_overlay_archive(cfg, static_cast<int64_t>(body.size()), static_cast<int64_t>(body.size()), 3);
    ASSERT_TRUE(retry.has_value()) << retry.error().to_string();
}

TEST(OverlayBase, PurgeJournalBlocksUpBeforeAVersion) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ASSERT_TRUE(ws::write_purge_journal(cfg.layout, "ov", {dir.path() + "/projects/ov.json"}).has_value());
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    const std::string spec = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto probe = ws::receive_overlay_tar(cfg, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const std::string sha = probe.error().to_string().substr(probe.error().to_string().find(prefix) + prefix.size(), 64);
    auto up = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha,
                             [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                 return std::expected<void, ws::IoError>{};
                             });
    ASSERT_FALSE(up.has_value());
    EXPECT_NE(up.error().to_string().find("purge journal"), std::string::npos) << up.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(cfg.layout.projects + "/ov.json"));
    EXPECT_FALSE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
}

TEST(OverlayBase, UpFailsClosedOnUnreadableRecord) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string record = cfg.layout.projects + "/ov.json";
    write_file(record, "{not json\n");
    const std::string before = ws::test::read_file(record);
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    const std::string spec = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    // Hash does not matter: the record is read after the tar is accepted, so
    // the hash must be the tar's. Compute it by a receive into a sink first.
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto probe = ws::receive_overlay_tar(cfg, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    ASSERT_FALSE(probe.has_value());
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const auto at = probe.error().to_string().find(prefix);
    ASSERT_NE(at, std::string::npos);
    const std::string sha = probe.error().to_string().substr(at + prefix.size(), 64);
    auto err = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha,
                              [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                  return std::expected<void, ws::IoError>{};
                              });
    ASSERT_FALSE(err.has_value());
    EXPECT_NE(err.error().to_string().find("read its record"), std::string::npos) << err.error().to_string();
    EXPECT_EQ(ws::test::read_file(record), before);
    auto versions = ws::load_overlay_versions(cfg, "ov");
    ASSERT_TRUE(versions.has_value());
    EXPECT_TRUE(versions->versions.empty());
}

TEST(OverlayBase, UpPinsLeaseUntilVersionIsRecorded) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    const std::string spec = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto probe = ws::receive_overlay_tar(cfg, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    ASSERT_FALSE(probe.has_value());
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const std::string sha = probe.error().to_string().substr(probe.error().to_string().find(prefix) + prefix.size(), 64);
    bool held_during_seed = false;
    auto seed = [&](const ws::OverlayProject &, std::string_view key, int64_t, std::string_view) {
        const std::string lease = ws::lease_path(cfg.layout, key);
        const int fd = ::open(lease.c_str(), O_RDWR);
        EXPECT_GE(fd, 0) << lease;
        held_during_seed = fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0;
        if (fd >= 0) {
            ::close(fd);
        }
        return std::expected<void, ws::IoError>{};
    };
    auto up = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha, seed);
    ASSERT_TRUE(up.has_value()) << up.error().to_string();
    EXPECT_TRUE(held_during_seed);
    EXPECT_FALSE(up->noop);
    EXPECT_EQ(up->version, 1);
    EXPECT_EQ(ws::test::read_file(ws::overlay_seeded_path(cfg, "ov", 1)), sha + "\n");
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
    const std::string lease = ws::lease_path(cfg.layout, "ov.1.dir-1");
    const int fd = ::open(lease.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(::flock(fd, LOCK_EX | LOCK_NB), 0) << "publication did not release the lease";
    ::close(fd);
    auto again = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha, seed);
    ASSERT_TRUE(again.has_value()) << again.error().to_string();
    EXPECT_TRUE(again->noop);
    EXPECT_EQ(again->version, 1);
}

TEST(OverlayBase, SeedFailureRestoresThePreviousRecord) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string record = cfg.layout.projects + "/ov.json";
    write_file(record, "{\"file\":\"old\",\"epoch\":4,\"down\":false,\"kind\":\"overlay\"}\n");
    const std::string before = ws::test::read_file(record);
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    const std::string spec = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto probe = ws::receive_overlay_tar(cfg, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const std::string sha = probe.error().to_string().substr(probe.error().to_string().find(prefix) + prefix.size(), 64);
    auto up = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha,
                             [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                 return std::expected<void, ws::IoError>{std::unexpected(ws::IoError{EIO, "seed failed"})};
                             });
    ASSERT_FALSE(up.has_value());
    EXPECT_NE(up.error().to_string().find("seed failed"), std::string::npos);
    EXPECT_EQ(ws::test::read_file(record), before);
    EXPECT_FALSE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
}

TEST(OverlayBase, PurgePathsNameTheTarDirNotARepository) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    ws::OverlayProject project;
    project.name = "ov";
    auto paths = ws::overlay_purge_paths(cfg, project);
    std::string joined;
    for (const std::string &path : paths) {
        joined += path;
        joined.push_back('\n');
    }
    EXPECT_NE(joined.find(ws::overlay_base_dir(cfg, "ov")), std::string::npos);
    EXPECT_NE(joined.find(cfg.layout.projects + "/ov.json"), std::string::npos);
    EXPECT_EQ(joined.find(cfg.layout.projects + "/ov.git"), std::string::npos);
    EXPECT_EQ(joined.find(cfg.layout.projects + "/ov.modules"), std::string::npos);
}

TEST(OverlayBase, FinishArchivesRemovesOnlyAFreePartial) {
    ws::test::TempDir dir;
    ws::Layout layout;
    layout.state = dir.path() + "/state";
    layout.projects = dir.path() + "/projects";
    layout.root = dir.path() + "/root";
    const std::string partial = dir.path() + "/out.tar.partial-sample";
    write_file(partial, "partial");
    ASSERT_TRUE(ws::write_archive_journal(layout, "sample", partial).has_value());
    ws::finish_archives(layout);
    EXPECT_FALSE(std::filesystem::exists(partial));
    EXPECT_FALSE(std::filesystem::exists(ws::archive_journal_path(layout, "sample")));

    const std::string held_partial = dir.path() + "/out.tar.partial-held";
    write_file(held_partial, "stay");
    ASSERT_TRUE(ws::write_archive_journal(layout, "held", held_partial).has_value());
    std::filesystem::create_directories(layout.state + "/leases");
    const std::string lease = ws::lease_path(layout, "held");
    const int fd = ::open(lease.c_str(), O_CREAT | O_RDWR, 0600);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(::flock(fd, LOCK_EX), 0);
    ws::finish_archives(layout);
    EXPECT_TRUE(std::filesystem::exists(held_partial));
    EXPECT_TRUE(std::filesystem::exists(ws::archive_journal_path(layout, "held")));
    ::close(fd);

    write_file(ws::archive_journal_path(layout, "bad"), "{\n");
    ws::finish_archives(layout);
    EXPECT_TRUE(std::filesystem::exists(ws::archive_journal_path(layout, "bad")));
}

TEST(OverlayBase, SnapshotPresentBlocksTarRemoval) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    write_file(cfg.layout.projects + "/ov.json",
               "{\"file\":\"x\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    versions.versions.push_back({2, "ov.1.dir-2", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    write_file(ws::overlay_tar_path(cfg, "ov", 1), "abc");
    write_file(ws::overlay_tar_path(cfg, "ov", 2), "abc");
    auto lock = ws::acquire_up_lock(cfg, "ov", "reclaim");
    ASSERT_TRUE(lock.has_value());
    PresentStore store("ov.1.dir-1");
    ASSERT_TRUE(ws::reclaim_overlay_base(cfg, store, "ov").has_value());
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 1)));
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "ov", 2)));
    auto loaded = ws::load_overlay_versions(cfg, "ov");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->versions.size(), 2u);
}

TEST(OverlayBase, ConstantsAreTheGoBudget) {
    EXPECT_EQ(ws::kMaxSpoolBytes, 16LL << 30);
    EXPECT_EQ(ws::kOverlayArchiveByteLimit, 32LL << 30);
    EXPECT_EQ(ws::kOverlayArchiveEntryLimit, 4096);
}

unsigned header_checksum(const unsigned char *header) {
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) {
        sum += (i >= 148 && i < 156) ? static_cast<unsigned>(' ') : header[i];
    }
    return sum;
}

std::string raw_header(std::string_view name, char typeflag, const unsigned char size_field[12]) {
    unsigned char header[512]{};
    std::memcpy(header, name.data(), std::min(name.size(), std::size_t{100}));
    std::memcpy(header + 100, "0000644", 7);
    std::memcpy(header + 124, size_field, 12);
    std::memset(header + 148, ' ', 8);
    header[156] = static_cast<unsigned char>(typeflag);
    std::memcpy(header + 257, "ustar", 5);
    const unsigned sum = header_checksum(header);
    std::snprintf(reinterpret_cast<char *>(header + 148), 8, "%06o", sum);
    header[154] = '\0';
    header[155] = ' ';
    return std::string(reinterpret_cast<char *>(header), 512);
}

std::string pax_record(std::string_view key, std::string_view value) {
    const std::string payload = std::string(key) + "=" + std::string(value) + "\n";
    for (int n = static_cast<int>(payload.size()) + 3; n < 10000; ++n) {
        const std::string prefix = std::to_string(n) + " ";
        if (prefix.size() + payload.size() == static_cast<std::size_t>(n)) {
            return prefix + payload;
        }
    }
    return {};
}

TEST(OverlayBase, Base256SizeIsAcceptedAndAHugeMemberIsNotBuffered) {
    unsigned char size5[12]{};
    size5[0] = 0x80;
    size5[11] = 5;
    std::string tar = raw_header("a.txt", '0', size5);
    tar += "hello";
    tar.append(512 - 5, '\0');
    tar.append(1024, '\0');
    ws::test::TempDir dir;
    write_file(dir("small.tar"), tar);
    EXPECT_TRUE(ws::validate_overlay_tar(dir("small.tar")).has_value());

    unsigned char huge[12]{};
    huge[0] = 0x80;
    const uint64_t nine_gib = 9ULL << 30;
    for (int i = 0; i < 8; ++i) {
        huge[4 + i] = static_cast<unsigned char>(nine_gib >> (56 - 8 * i));
    }
    ws::test::TempDir huge_dir;
    write_file(huge_dir("huge.tar"), raw_header("a.txt", '0', huge));
    struct rusage before {};
    ASSERT_EQ(::getrusage(RUSAGE_SELF, &before), 0);
    auto err = ws::validate_overlay_tar(huge_dir("huge.tar"));
    struct rusage after {};
    ASSERT_EQ(::getrusage(RUSAGE_SELF, &after), 0);
    ASSERT_FALSE(err.has_value());
    EXPECT_NE(err.error().to_string().find("unexpected EOF"), std::string::npos) << err.error().to_string();
    EXPECT_EQ(err.error().to_string().find("invalid size"), std::string::npos) << err.error().to_string();
    EXPECT_LT(after.ru_maxrss - before.ru_maxrss, 64L * 1024) << "validate allocated the declared member";
}

TEST(OverlayBase, PaxPathAndSizeAndGnuLongLinkMatchGo) {
    ws::test::TempDir dir;
    unsigned char zero_size[12]{};
    const std::string escape = pax_record("path", "../out");
    ASSERT_FALSE(escape.empty());
    unsigned char pax_size[12]{};
    const std::string octal = ustar_octal(static_cast<uint64_t>(escape.size()), 12);
    std::memcpy(pax_size, octal.data(), 12);
    std::string bad = raw_header("./PaxHeaders.0", 'x', pax_size);
    bad += escape;
    bad.append((512 - (escape.size() % 512)) % 512, '\0');
    bad += raw_header("a.txt", '0', zero_size);
    bad.append(1024, '\0');
    write_file(dir("escape.tar"), bad);
    auto refused = ws::validate_overlay_tar(dir("escape.tar"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_NE(refused.error().to_string().find("leaves the tree"), std::string::npos) << refused.error().to_string();

    const std::string sized = pax_record("size", "5");
    unsigned char sized_field[12]{};
    const std::string sized_octal = ustar_octal(static_cast<uint64_t>(sized.size()), 12);
    std::memcpy(sized_field, sized_octal.data(), 12);
    std::string sized_tar = raw_header("./PaxHeaders.0", 'x', sized_field);
    sized_tar += sized;
    sized_tar.append((512 - (sized.size() % 512)) % 512, '\0');
    sized_tar += raw_header("a.txt", '0', zero_size);
    sized_tar += "hello";
    sized_tar.append(512 - 5, '\0');
    sized_tar.append(1024, '\0');
    write_file(dir("sized.tar"), sized_tar);
    auto sized_ok = ws::validate_overlay_tar(dir("sized.tar"));
    EXPECT_TRUE(sized_ok.has_value()) << (sized_ok ? "" : sized_ok.error().to_string());

    const std::string link = "somewhere-long";
    unsigned char link_size[12]{};
    const std::string link_octal = ustar_octal(static_cast<uint64_t>(link.size()), 12);
    std::memcpy(link_size, link_octal.data(), 12);
    std::string gnu = raw_header("././@LongLink", 'K', link_size);
    gnu += link;
    gnu.append((512 - (link.size() % 512)) % 512, '\0');
    gnu += raw_header("l", '2', zero_size);
    gnu.append(1024, '\0');
    write_file(dir("longlink.tar"), gnu);
    auto link_ok = ws::validate_overlay_tar(dir("longlink.tar"));
    EXPECT_TRUE(link_ok.has_value()) << (link_ok ? "" : link_ok.error().to_string());
}

TEST(OverlayBase, ReservedPrefixVersionAndRestartAreRefused) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    std::string name = "arch-";
    name += std::string(32, 'a');
    const std::string spec = "version: 1\nproject: " + name + "\npath: " + dir.path() + "/paths/ov\n";
    auto reserved = ws::overlay_up(cfg, pipe_of(spec), pipe_of("x"), 1, std::string(64, '0'),
                                   [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                       return std::expected<void, ws::IoError>{};
                                   });
    ASSERT_FALSE(reserved.has_value());
    EXPECT_NE(reserved.error().to_string().find("reserved snapshot prefix"), std::string::npos)
        << reserved.error().to_string();
    EXPECT_FALSE(std::filesystem::exists(ws::overlay_base_dir(cfg, name)));

    const std::string version = "version: 2\nproject: ov\npath: " + dir.path() + "/paths/ov\n";
    auto bad_version = ws::overlay_up(cfg, pipe_of(version), pipe_of("x"), 1, std::string(64, '0'),
                                      [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                          return std::expected<void, ws::IoError>{};
                                      });
    ASSERT_FALSE(bad_version.has_value());
    EXPECT_NE(bad_version.error().to_string().find("version must be 1"), std::string::npos);

    const std::string restart = "version: 1\nproject: ov\npath: " + dir.path() + "/paths/ov\nrestart: always\n";
    auto bad_restart = ws::overlay_up(cfg, pipe_of(restart), pipe_of("x"), 1, std::string(64, '0'),
                                      [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                          return std::expected<void, ws::IoError>{};
                                      });
    ASSERT_FALSE(bad_restart.has_value());
    EXPECT_NE(bad_restart.error().to_string().find("restart must be no or unless-stopped"), std::string::npos)
        << bad_restart.error().to_string();
}

// R14: overlay_up parses through ws::parse_project_file, the one project-file
// parser. Its old private line parser refused a nested folder block outright;
// Go's parseProjectFile (yaml.v3, KnownFields) fills folder and brings the
// base up. The case fails while that parser is back.
TEST(OverlayBase, UpLoadsANestedFolderBlock) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    const std::string path = dir.path() + "/paths/ov";
    const std::string spec = "version: 1\nproject: ov\npath: " + path +
                             "\nfolder:\n  max_upper_bytes: 1G\n  build_dirs:\n    - build\n    - out/lib\n";
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto probe = ws::receive_overlay_tar(cfg, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    ASSERT_FALSE(probe.has_value());
    const std::string prefix = "overlay create: the tar's sha256 is ";
    const std::string sha = probe.error().to_string().substr(probe.error().to_string().find(prefix) + prefix.size(), 64);
    auto up = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha,
                             [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                 return std::expected<void, ws::IoError>{};
                             });
    ASSERT_TRUE(up.has_value()) << up.error().to_string();
    EXPECT_EQ(up->version, 1);
    ASSERT_TRUE(std::filesystem::exists(cfg.layout.projects + "/ov.json"));
    // The landed parser reads the same bytes back with the nested block filled,
    // not dropped.
    ws::ProjectConfig parsed_cfg;
    parsed_cfg.layout = cfg.layout;
    parsed_cfg.project_paths = cfg.project_paths;
    auto file = ws::parse_project_file(parsed_cfg, spec);
    ASSERT_TRUE(file.has_value()) << file.error().to_string();
    ASSERT_TRUE(file->has_folder);
    EXPECT_EQ(file->folder.max_upper_bytes, "1G");
    EXPECT_EQ(file->folder.build_dirs, (std::vector<std::string>{"build", "out/lib"}));
}

TEST(OverlayBase, ReclaimSkipsABusyBaseWithoutWaiting) {
    ws::test::TempDir dir;
    ws::OverlayConfig cfg = config_of(dir.path());
    cfg.lock_timeout = std::chrono::seconds{2};
    auto write_base = [&](const std::string &name) {
        write_file(cfg.layout.projects + "/" + name + ".json",
                   "{\"file\":\"x\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n");
        ws::OverlayVersions versions;
        versions.versions_null = false;
        versions.versions.push_back({1, ws::overlay_version_key(name, 1, 1), "", 0});
        versions.versions.push_back({2, ws::overlay_version_key(name, 1, 2), "", 0});
        ASSERT_TRUE(ws::save_overlay_versions(cfg, name, versions).has_value());
        write_file(ws::overlay_tar_path(cfg, name, 1), "abc");
        write_file(ws::overlay_tar_path(cfg, name, 2), "abc");
    };
    write_base("busy");
    write_base("free");
    MissingStore store;
    // "Does not wait" is an event, not a duration. A wall clock said otherwise
    // under load: 409 ms and 2870 ms against a 400 ms bound, correct code both
    // times (2026-12-16).
    //
    // The call through the release: this test lets the lock go first, and then
    // the caller makes a reclaim call sized to fit in the 60 s deadline. A call
    // that returned while the lock was still held did not wait on it; a call
    // still running after the release may have waited and cannot pass. Calling
    // through the release, rather than letting go the instant a call returns,
    // keeps this test's own steps out of the window the call is checked in.
    //
    // A waiting call and a skipping one return the same thing - the wait runs
    // out at lock_timeout and reclaim_overlay_archives continues - so neither
    // result nor the busy base tells them apart; the lock still being held when
    // the call returned is the property.
    //
    // Two answers to "was the lock still held" failed before this one. A flag
    // both the caller and this test wrote and read could be read across the
    // holder's release, and a flag the holder read just after a release cannot
    // tell a skip's return from that release. Now each fact has one writer and
    // one reader, all ordered by atomics: this test writes released, the holder
    // reads it; the call's thread writes returned, this test reads it; the
    // holder writes held_at_release, read after the join.
    //
    // A flag once set stays set, so a waiting call that did return in those
    // few microseconds would be indistinguishable from a call that returned
    // after the release, and so would pass. It did not pass against the
    // waiter mutant when measured; a strict proof would have to order the
    // return before the release, which no flock API gives a skip.
    //
    // The 60 s deadline below fails instead of hanging when the call never
    // returns; it is not the property, and no passing run depends on its value.
    int release[2] = {-1, -1};
    int let_go[2] = {-1, -1};
    ASSERT_EQ(::pipe(release), 0);
    ASSERT_EQ(::pipe(let_go), 0);
    std::atomic<bool> acquired{false};
    std::atomic<bool> caller_ran{false};
    std::atomic<bool> returned{false};
    // This test writes; the holder alone reads.
    std::atomic<bool> released{false};
    // The holder writes; this test alone reads, after the join.
    std::atomic<bool> held_at_release{false};
    std::atomic<bool> holder_done{false};
    // The holder closes its own read ends, after the lock is gone: a closed read
    // end under a live writer is SIGPIPE, and a reader that hit EOF at once
    // would drop the lock the test means to keep.
    std::thread holder([&] {
        auto lock = ws::acquire_up_lock(cfg, "busy", "holding the base");
        EXPECT_TRUE(lock.has_value()) << lock.error().to_string();
        acquired = true;
        char go = 0;
        while (::read(release[0], &go, 1) < 0 && errno == EINTR) {
        }
        ::close(release[0]);
        if (!returned) {
            held_at_release = true;
        } else {
            // Let the call that did return finish before the lock moves on.
            while (!caller_ran) {
                std::this_thread::yield();
            }
        }
        while (::read(let_go[0], &go, 1) < 0 && errno == EINTR) {
        }
        ::close(let_go[0]);
        holder_done = true;
    });
    while (!acquired && !holder_done) {
        std::this_thread::yield();
    }
    EXPECT_TRUE(acquired) << "the holder did not take the busy base's lock";
    // A call that fits in the deadline whatever it does: a skip takes
    // microseconds, a wait one lock_timeout of 2 s, and 60 s leaves room for
    // both to be wrong slowly.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    std::expected<void, ws::IoError> reclaimed;
    std::thread caller([&] {
        while (!released) {
            std::this_thread::yield();
        }
        reclaimed = ws::reclaim_overlay_archives(cfg, store);
        returned = true;
        caller_ran = true;
    });
    released = true;
    const char go = 'x';
    EXPECT_EQ(::write(release[1], &go, 1), 1);
    ::close(release[1]);
    while (!returned && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    const bool stuck = !returned;
    EXPECT_FALSE(stuck) << "reclaim_overlay_archives did not return within 60 s";
    EXPECT_FALSE(held_at_release) << "the lock was released before the reclaim call returned";
    EXPECT_EQ(::write(let_go[1], &go, 1), 1);
    ::close(let_go[1]);
    if (stuck) {
        holder.detach();
        caller.detach();
        return;
    }
    caller.join();
    holder.join();
    ASSERT_TRUE(reclaimed.has_value()) << reclaimed.error().to_string();
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "busy", 1)));
    EXPECT_FALSE(std::filesystem::exists(ws::overlay_tar_path(cfg, "free", 1)));
    EXPECT_TRUE(std::filesystem::exists(ws::overlay_tar_path(cfg, "free", 2)));
}

#if defined(WS_TESTHOOKS)

TEST(OverlayBase, KillPointsDieInAForkedChild) {
    const std::string tar = ustar({{"a.txt", '0', "a.txt"}});
    ws::test::TempDir probe_dir;
    ws::OverlayConfig probe = config_of(probe_dir.path());
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    ASSERT_EQ(::write(fds[1], tar.data(), tar.size()), static_cast<ssize_t>(tar.size()));
    ::close(fds[1]);
    const int sink = ::open(probe_dir("sink").c_str(), O_CREAT | O_RDWR, 0600);
    auto mismatch =
        ws::receive_overlay_tar(probe, fds[0], static_cast<int64_t>(tar.size()), std::string(64, '0'), sink);
    ::close(fds[0]);
    ::close(sink);
    const std::string prefix = "overlay create: the tar's sha256 is ";
    ASSERT_FALSE(mismatch.has_value());
    const std::string sha =
        mismatch.error().to_string().substr(mismatch.error().to_string().find(prefix) + prefix.size(), 64);

    const char *points[] = {"overlay-record", "overlay-tar", "overlay-seeded", "overlay-version"};
    for (const char *point : points) {
        ws::test::TempDir one;
        const pid_t pid = ::fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            ::setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", point, 1);
            ws::OverlayConfig cfg;
            cfg.layout.root = one.path() + "/root";
            cfg.layout.state = one.path() + "/state";
            cfg.layout.projects = one.path() + "/projects";
            cfg.project_paths = {one.path()};
            cfg.request_timeout = std::chrono::seconds{5};
            for (const std::string &d : {cfg.layout.root, cfg.layout.state, cfg.layout.projects, one.path() + "/paths"}) {
                ::mkdir(d.c_str(), 0700);
            }
            const std::string spec = "version: 1\nproject: ov\npath: " + one.path() + "/paths/ov\n";
            auto up = ws::overlay_up(cfg, pipe_of(spec), pipe_of(tar), static_cast<int64_t>(tar.size()), sha,
                                     [](const ws::OverlayProject &, std::string_view, int64_t, std::string_view) {
                                         return std::expected<void, ws::IoError>{};
                                     });
            ::_exit(up ? 0 : 1);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << point << " status " << status;
        const std::string projects = one.path() + "/projects";
        const bool record = std::filesystem::exists(projects + "/ov.json");
        const bool archived = std::filesystem::exists(projects + "/ov.overlay/1.tar");
        const bool seeded = std::filesystem::exists(projects + "/ov.overlay/1.seeded");
        const bool versions = std::filesystem::exists(projects + "/ov.overlay/versions.json");
        if (std::string(point) == "overlay-record") {
            EXPECT_TRUE(record);
            EXPECT_FALSE(archived);
        } else if (std::string(point) == "overlay-tar") {
            EXPECT_TRUE(archived);
            EXPECT_FALSE(seeded);
            EXPECT_FALSE(versions);
        } else if (std::string(point) == "overlay-seeded") {
            EXPECT_TRUE(seeded);
            EXPECT_FALSE(versions);
        } else {
            EXPECT_TRUE(versions);
        }
    }
}

#endif
