// SPDX-License-Identifier: GPL-2.0-or-later
//
// The space ledger's published view against tests/formats/space-view.golden
// (the row "at is volatile; other numbers are the case's sample") and the pure
// decision cases of internal/engine/spaceloop_test.go, which this file ports
// as they are: the Go cases that start the loop, run reclaim episodes or sample
// real filesystems are not here.

#include <sys/stat.h>

#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

#include "core/json_go.hpp"
#include "core/space_ledger.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif

namespace {

using ws::FsView;
using ws::SpaceJob;
using ws::SpaceLedgerState;
using ws::SpaceSample;
using ws::Thresholds;

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    EXPECT_TRUE(raw.starts_with("# golden ")) << path;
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

// replaceVolatileKeys for the one key the space-view row names ("at", clock):
// its value is the placeholder when the value is RFC3339Nano ending in Z
// (format_corpus_norm_test.go clockZ). Every other byte stays.
std::string normalize_at(const std::string &bytes, bool *matched) {
    const std::string key = "\"at\":\"";
    const std::size_t at = bytes.find(key);
    *matched = at != std::string::npos;
    if (!*matched) {
        return bytes;
    }
    const std::size_t start = at + key.size();
    const std::size_t end = bytes.find('"', start);
    *matched = end != std::string::npos;
    if (!*matched) {
        return bytes;
    }
    bool shape = end - start >= 20 && bytes[end - 1] == 'Z' && bytes[start + 4] == '-' &&
                 bytes[start + 7] == '-' && bytes[start + 10] == 'T' && bytes[start + 13] == ':' &&
                 bytes[start + 16] == ':';
    for (std::size_t i = start; shape && i < end - 1; ++i) {
        const char c = bytes[i];
        if (!((c >= '0' && c <= '9') || c == '-' || c == 'T' || c == ':' || c == '.')) {
            shape = false;
        }
    }
    *matched = shape;
    if (!shape) {
        return bytes;
    }
    return bytes.substr(0, start) + "<volatile:clock>" + bytes.substr(end);
}

// fakeFS of spaceloop_test.go: one filesystem of 1000 MiB: LOW=100 MiB,
// HIGH=200 MiB, E=50 MiB.
FsView fake_fs(uint64_t free, uint64_t free_inodes) {
    FsView v;
    v.dev = 1;
    v.paths = {"/fake"};
    v.size = 1000 * ws::kMib;
    v.free = free;
    v.inodes = 100000;
    v.free_inodes = free_inodes;
    return v;
}

SpaceSample fake_sample(uint64_t free, uint64_t free_inodes) {
    SpaceSample s;
    s.filesystems = {fake_fs(free, free_inodes)};
    s.mem_size = 1000 * ws::kMib;
    return s;
}

SpaceJob job(uint64_t id, uint64_t reserve, uint64_t dev = 1) {
    SpaceJob j;
    j.id = id;
    j.kind = "job";
    j.project = "p";
    j.reserve = reserve;
    j.dev = dev;
    return j;
}

} // namespace

// The writer's bytes equal space-view.golden after the README's normalization
// ("at" volatile). The sample and the booking are the corpus case's
// (format_corpus_more_test.go corpusSpaceView).
TEST(SpaceLedger, PublishedViewMatchesGolden) {
    SpaceLedgerState st;
    st.sample.at = "2026-12-14T09:15:00Z"; // Go RFC3339: no fraction
    st.sample.mem_headroom = 4096;
    st.sample.mem_source = "MemAvailable";
    st.sample.mem_size = 8192;
    st.sample.psi_mem = 1.5;
    st.sample.psi_cpu = 0.25;
    st.sample.fds = 7;
    st.sample.procs = 3;
    st.sample.fuse_mounts = 1;
    st.sample.fuse_mount_max = 1000;
    FsView root;
    root.dev = 1;
    root.paths = {"/corpus/root"};
    root.size = 1 << 20;
    root.free = 1 << 19;
    root.inodes = 1000;
    root.free_inodes = 900;
    st.sample.filesystems = {root};
    SpaceJob f;
    f.id = 1;
    f.kind = "folder";
    f.project = "demo";
    f.key = "fj";
    f.reserve = 4096;
    f.basis = "folder cap";
    f.dev = 1;
    f.created = true;
    st.live = {f};

    const std::string bytes =
        ws::space_view_bytes(st, st.sample.at, "ok", /*reclaim_running=*/false, /*reclaim_episodes=*/0);
    bool matched = false;
    const std::string got = normalize_at(bytes, &matched);
    EXPECT_TRUE(matched) << "at is not an RFC3339Nano clock: " << bytes;
    const std::string want = golden_body("space-view");
    EXPECT_EQ(got, want);
    if (got != want) {
        std::fprintf(stderr, "space-view bytes:\n%s\n", bytes.c_str());
    }
}

// publish writes <state>/space.json through writeAtomic; an empty path writes
// nothing (spaceloop.go:618).
TEST(SpaceLedger, PublishWritesStateFile) {
    ws::test::TempDir dir;
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    SpaceLedgerState st;
    st.sample.mem_source = "MemAvailable";
    st.sample.mem_headroom = 1 << 30;
    st.sample.mem_size = 1 << 30;

    const std::string path = state + "/space.json";
    ASSERT_TRUE(ws::publish_space_view("", st, "2026-12-14T09:15:00Z", "ok", false, 0));
    EXPECT_EQ(ws::test::read_file(path), "");

    ASSERT_TRUE(ws::publish_space_view(path, st, "2026-12-14T09:15:00Z", "ok", false, 0));
    EXPECT_EQ(ws::test::read_file(path), ws::space_view_bytes(st, "2026-12-14T09:15:00Z", "ok", false, 0));
    const std::string on_disk = ws::test::read_file(path);
    EXPECT_TRUE(on_disk.ends_with("}\n"));
    // view() starts both slices nil; encoding/json writes null, measured against
    // Go's publish on an empty ledger (w4d2 probe, 2026-12-13).
    const std::string empty_view = ws::space_view_bytes({}, "2026-12-14T09:15:00Z", "ok", false, 0);
    EXPECT_NE(empty_view.find("\"filesystems\":null"), std::string::npos) << empty_view;
    EXPECT_NE(empty_view.find("\"jobs\":null"), std::string::npos) << empty_view;
    const auto parsed = ws::json::parse(on_disk);
    ASSERT_TRUE(parsed) << parsed.error();
    EXPECT_FALSE(parsed->field("memory_short")->boolean());
    // A headroom under memory's LOW shows as memory_short in the published file.
    st.sample.mem_headroom = 1;
    ASSERT_TRUE(ws::publish_space_view(path, st, "2026-12-14T09:16:00Z", "ok", false, 0));
    const auto again = ws::json::parse(ws::test::read_file(path));
    ASSERT_TRUE(again) << again.error();
    EXPECT_TRUE(again->field("memory_short")->boolean());
}

// TestThresholds: thresholdsFor.
TEST(SpaceLedger, Thresholds) {
    using namespace ws;
    Thresholds th = thresholds_for(1000 * ws::kMib, kLowBytesCap);
    EXPECT_EQ(th.low, 100 * ws::kMib);
    EXPECT_EQ(th.high, 200 * ws::kMib);
    EXPECT_EQ(th.critical, 50 * ws::kMib);
    th = thresholds_for(uint64_t{512} << 30, kLowBytesCap);
    EXPECT_EQ(th.low, uint64_t{16} << 30);
    th = thresholds_for(99'000'000, kLowInodesCap);
    EXPECT_EQ(th.low, uint64_t{1'000'000});
}

// TestSpaceDefaultReservation: a folder without a cap reserves the configured
// default (never 0); with one, the cap itself.
TEST(SpaceLedger, DefaultReservation) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.default_reserve = 64 * ws::kMib;
    auto [r, basis] = st.reservation("folder", nullptr, 0, 0);
    EXPECT_EQ(r, 64 * ws::kMib);
    EXPECT_EQ(basis, "default");
    const uint64_t cap = 100 * ws::kMib;
    std::tie(r, basis) = st.reservation("folder", &cap, 0, 0);
    EXPECT_EQ(r, 100 * ws::kMib);
    EXPECT_EQ(basis, "folder cap");
}

// TestSpaceDefaultIsFloor: a warm tree below the default never lowers the
// reservation under it.
TEST(SpaceLedger, DefaultIsFloor) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.default_reserve = 64 * ws::kMib;
    auto [r, basis] = st.reservation("job", nullptr, 15 * ws::kMib, 0);
    EXPECT_EQ(r, 64 * ws::kMib);
    EXPECT_EQ(basis, "default");
    std::tie(r, basis) = st.reservation("job", nullptr, 100 * ws::kMib, 0);
    EXPECT_EQ(r, 100 * ws::kMib);
    EXPECT_EQ(basis, "warm tree");
}

// TestSpaceReservationCeiling: a reservation never exceeds its ceiling (a
// stand-in of 25 % of MemTotal), and the ceiling's own arithmetic.
TEST(SpaceLedger, ReservationCeiling) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.default_reserve = 64 * ws::kMib;
    auto [r, basis] = st.reservation("job", nullptr, 300 * ws::kMib, 100 * ws::kMib);
    EXPECT_EQ(r, 100 * ws::kMib);
    EXPECT_EQ(basis, "warm tree, capped at 25% of MemTotal");
    std::tie(r, basis) = st.reservation("job", nullptr, 300 * ws::kMib, 100 * ws::kMib);
    EXPECT_EQ(r, 100 * ws::kMib);
    auto [c, why] = ws::reservation_ceiling(uint64_t{64} << 30);
    EXPECT_EQ(c, uint64_t{16} << 30);
    EXPECT_EQ(why, "25% of MemTotal");
    // Go applies the ceiling after the warm tree to both bases: the stand-in
    // ceiling of 100 MiB is above the 64 MiB default, so it changes nothing.
    std::tie(r, basis) = st.reservation("job", nullptr, 0, 100 * ws::kMib);
    EXPECT_EQ(r, 64 * ws::kMib);
    EXPECT_EQ(basis, "default");
}

// TestSpaceSumSaturates (SP-2): sums saturate instead of wrapping.
TEST(SpaceLedger, SumSaturates) {
    SpaceLedgerState st;
    st.live = {job(99, uint64_t{1} << 63), job(100, uint64_t{1} << 63)};
    const auto [booked, n] = st.sums(1, 0);
    EXPECT_EQ(booked, UINT64_MAX);
    EXPECT_EQ(n, 2);
    EXPECT_EQ(ws::json::Value::integer(4096).dump(), "4096");
    EXPECT_EQ(ws::json::Value::integer(-1).dump(), "-1");
    EXPECT_EQ(ws::json::Value::integer(0).dump(), "0");
}

// TestSpaceMemoryThresholdsFromMemory: memory thresholds derive from MemTotal,
// not from the store's filesystem.
TEST(SpaceLedger, MemoryThresholdsFromMemory) {
    SpaceLedgerState st;
    st.sample = fake_sample(400ULL << 30, 90000);
    st.sample.filesystems[0].size = 500ULL << 30;
    st.sample.mem_headroom = uint64_t{7} << 30;
    st.sample.mem_source = "MemAvailable";
    st.sample.mem_size = uint64_t{8} << 30;
    st.default_reserve = 64 * ws::kMib;
    // The Go case admits one job through admit(); the decision admit() reads is
    // fits() on the sample with that one queued job.
    SpaceJob j = job(1, 64 * ws::kMib);
    st.queue = {j};
    const ws::FitDecision d = st.fits(st.sample, j);
    EXPECT_TRUE(d.ok) << d.why;
    const Thresholds th = st.sample.memory();
    EXPECT_EQ(th.low, (uint64_t{8} << 30) / 10);
    EXPECT_EQ(th.critical, th.low / 2);
}

// TestSpaceInodesNamed: inode exhaustion is named as such.
TEST(SpaceLedger, InodesNamed) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 100);
    SpaceJob j = job(1, 1);
    st.queue = {j};
    const ws::FitDecision d = st.fits(st.sample, j);
    EXPECT_FALSE(d.ok);
    EXPECT_NE(d.why.find("inode exhaustion"), std::string::npos) << d.why;
    EXPECT_NE(d.why.find("100 of 100000 inodes free"), std::string::npos) << d.why;
}

// TestSpaceFuseMountLimit: a folder create is refused at once, naming both
// numbers, when one more FUSE mount would pass mount_max; a job is not limited
// by FUSE mounts.
TEST(SpaceLedger, FuseMountLimit) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.sample.fuse_mounts = 10;
    st.sample.fuse_mount_max = 11;
    SpaceJob a;
    a.id = 1;
    a.kind = "folder";
    a.project = "p";
    a.key = "a";
    a.reserve = 1;
    a.dev = 1;
    st.live = {a};
    st.queue = {a};
    // The first create found the ledger empty: 10 of 11 fits.
    SpaceLedgerState empty;
    empty.sample = st.sample;
    empty.queue = {a};
    EXPECT_TRUE(empty.fits(st.sample, a).ok);
    // The second: "a" is live, uncreated, and this one queued.
    const ws::FitDecision d = st.fits(st.sample, a);
    EXPECT_FALSE(d.ok);
    EXPECT_NE(d.why.find("10 FUSE mounts are mounted and 2 folder creates"), std::string::npos) << d.why;
    EXPECT_NE(d.why.find("mount_max=11"), std::string::npos) << d.why;
    SpaceJob k = job(2, 1);
    st.queue = {k};
    EXPECT_TRUE(st.fits(st.sample, k).ok);
}

// B3: free - the bookings - E > LOW. With 400 MiB free, a 90 MiB reservation
// and jobs refused at their cap, the first fits (400-90-50=260 > 100), the
// second too (400-180-50=170 > 100), the third does not (400-270-50=80 < 100)
// with the measured numbers. (TestSpaceReservationRefuses, its fit lines.)
TEST(SpaceLedger, ReservationRefuses) {
    SpaceLedgerState st;
    st.sample = fake_sample(400 * ws::kMib, 90000);
    st.default_reserve = 1;
    const uint64_t reserve = 90 * ws::kMib;
    SpaceJob j1 = job(1, reserve);
    st.queue = {j1};
    EXPECT_TRUE(st.fits(st.sample, j1).ok);
    std::tie(j1.reserve, j1.basis) = st.reservation("job", nullptr, 90 * ws::kMib, 0);
    EXPECT_EQ(j1.basis, "warm tree");
    SpaceJob j2 = job(2, reserve);
    st.queue = {j1, j2};
    EXPECT_TRUE(st.fits(st.sample, j2).ok);
    SpaceJob j3 = job(3, reserve);
    st.queue = {j1, j2, j3};
    const ws::FitDecision d = st.fits(st.sample, j3);
    EXPECT_FALSE(d.ok);
    for (const char *want : {"free 419430400", "over 3 jobs", "LOW=104857600"}) {
        EXPECT_NE(d.why.find(want), std::string::npos) << want << " in " << d.why;
    }
    ASSERT_NE(d.short_fs, nullptr);
    EXPECT_EQ(d.short_fs->paths[0], "/fake");
}

// TestSpaceMemoryAdmission, its pure part: memory short blocks admission
// exactly as bytes short; a booking counts while the job waits.
TEST(SpaceLedger, MemoryAdmission) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.sample.mem_headroom = 300 * ws::kMib;
    st.sample.mem_source = "cgroup";
    st.default_reserve = 64 * ws::kMib;
    // 300 - 64 - 50 = 186 > 100 admits one; 300 - 2 x 64 - 50 = 122 > 100 two;
    // 300 - 192 - 50 = 58 <= 100 not a third.
    SpaceJob j1 = job(1, 64 * ws::kMib);
    st.queue = {j1};
    EXPECT_TRUE(st.fits(st.sample, j1).ok);
    SpaceJob j2 = job(2, 64 * ws::kMib);
    st.queue = {j1, j2};
    EXPECT_TRUE(st.fits(st.sample, j2).ok);
    SpaceJob j3 = job(3, 64 * ws::kMib);
    st.queue = {j1, j2, j3};
    const ws::FitDecision d = st.fits(st.sample, j3);
    EXPECT_FALSE(d.ok);
    EXPECT_NE(d.why.find("headroom 314572800 bytes (cgroup)"), std::string::npos) << d.why;
    EXPECT_EQ(d.why.rfind("memory short", 0), 0u) << d.why;
    // PSI over 20 % is short whatever the headroom.
    st.sample.mem_headroom = 900 * ws::kMib;
    st.sample.psi_mem = 35;
    const ws::FitDecision psi = st.fits(st.sample, j3);
    EXPECT_FALSE(psi.ok);
    EXPECT_EQ(psi.why, "memory short: PSI memory some avg10=35.00 > 20");
}

// TestSpaceFolderLifetime, its pure part: a created folder stays booked at its
// cap; a failed create releases at once (folderCreated(false) drops it).
TEST(SpaceLedger, FolderLifetime) {
    SpaceLedgerState st;
    st.sample = fake_sample(900 * ws::kMib, 90000);
    st.default_reserve = 64 * ws::kMib;
    auto folder = [](uint64_t id, const std::string &key) {
        SpaceJob j = job(id, 64 * ws::kMib);
        j.kind = "folder";
        j.key = key;
        return j;
    };
    SpaceJob a = folder(1, "a");
    a.created = true;
    SpaceJob b = folder(2, "b");
    b.created = true;
    // c's create failed: folderCreated(c, false) deleted it from live.
    st.live = {a, b};
    auto [booked, n] = st.sums(1, 0);
    EXPECT_EQ(n, 2);
    EXPECT_EQ(booked, 2 * 64 * ws::kMib);
    st.live = {b}; // dropFolder("a")
    std::tie(booked, n) = st.sums(1, 0);
    EXPECT_EQ(n, 1);
}

// B3 as healthy sees it: HIGH holds when free is at least the bookings plus
// E + HIGH; an unmeasurable filesystem is skipped (not reclaimable).
TEST(SpaceLedger, Healthy) {
    SpaceLedgerState st;
    st.sample = fake_sample(400 * ws::kMib, 90000);
    EXPECT_TRUE(st.healthy(st.sample));
    st.sample.filesystems[0].free = 200 * ws::kMib; // E + HIGH is 250 MiB: 200 < 250
    EXPECT_FALSE(st.healthy(st.sample));
    st.sample.filesystems[0].free = 400 * ws::kMib;
    st.sample.mem_source = "MemAvailable"; // the default sample has no memory source
    st.sample.mem_headroom = 250 * ws::kMib; // E + HIGH of 1000 MiB holds exactly
    st.sample.mem_size = 1000 * ws::kMib;
    EXPECT_TRUE(st.healthy(st.sample));
    st.sample.filesystems[0].free_inodes = 0; // bytes do not cover for inodes
    EXPECT_FALSE(st.healthy(st.sample));
    st.sample.filesystems[0].free_inodes = 90000;
    EXPECT_TRUE(st.healthy(st.sample));
    st.sample.mem_headroom = 250 * ws::kMib - 1; // one byte under E + HIGH is short (<)
    EXPECT_FALSE(st.healthy(st.sample));
    st.sample.mem_source.clear();
    st.sample.mem_headroom = 0; // no source: memory is not judged
    st.sample.filesystems[0].free = 0;
    st.sample.filesystems[0].free_inodes = 0;
    st.sample.filesystems[0].error = "statfs /fake: no such file or directory";
    EXPECT_TRUE(st.healthy(st.sample));
    EXPECT_FALSE(st.short_now(st.sample));
}

// short: LOW broken on bytes or inodes, memory short, or a queued job waits.
TEST(SpaceLedger, Short) {
    SpaceLedgerState st;
    st.sample = fake_sample(400 * ws::kMib, 90000);
    EXPECT_FALSE(st.short_now(st.sample));
    st.sample.filesystems[0].free = 100 * ws::kMib;
    EXPECT_FALSE(st.short_now(st.sample)); // LOW broken is < LOW, not <=
    st.sample.filesystems[0].free = 100 * ws::kMib - 1;
    EXPECT_TRUE(st.short_now(st.sample));
    st.sample = fake_sample(400 * ws::kMib, 90000);
    st.queue = {job(1, 1)};
    EXPECT_TRUE(st.short_now(st.sample));
    st.queue.clear();
    st.sample.mem_source = "MemAvailable";
    st.sample.mem_headroom = 100 * ws::kMib - 1;
    st.sample.mem_size = 1000 * ws::kMib;
    EXPECT_TRUE(st.short_now(st.sample));
    EXPECT_TRUE(st.sample.memory_short());
}
