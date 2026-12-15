// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sampler (core/space_sample.cpp) against Go's sampling functions of
// internal/engine/spaceloop.go. The expected readings are Go's, recorded on
// this host by a temporary probe in package engine over the fixtures in
// tests/testdata/space-sample (its output and provenance: that directory's
// README.md, go-probe.out, go-numbers.out, go-numbers-probe.go.txt); none was
// taken from the C++ port. The Go tests spaceloop_test.go runs start the loop,
// run reclaim episodes or sample the host's real filesystems; those are the
// ledger's cases (space_ledger_test.cpp) and this host's, and are not here.

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/space_sample.hpp"
#include "support.hpp"

#ifndef WS_CPP_DIR
#error "WS_CPP_DIR: the cpp/ source directory"
#endif

namespace {

using ws::EnginePaths;
using ws::FsView;
using ws::QuotaSettings;
using ws::Sampler;
using ws::SpaceSample;

/// config.go's user_quota default is "auto"; these cases measure no quota.
const QuotaSettings kNoQuota{"off", 0};

const std::string kBase = std::string(WS_CPP_DIR) + "/tests/testdata/space-sample";

std::string reading(const std::string &rel) { return kBase + "/" + rel; }

/// A Sampler over the fixtures: the engine paths under DIR, statfs declining
/// every path (empty FsView).
Sampler fixture_sampler(const ws::test::TempDir &dir, int64_t clock_sec = 1765689600) {
    Sampler s;
    s.paths.proc_meminfo = reading("readings/meminfo");
    s.paths.proc_pressure_dir = reading("readings/pressure");
    s.paths.proc_self_mountinfo = reading("fuse-default/mountinfo");
    s.paths.fuse_conf = reading("fuse-default/fuse.conf");
    s.paths.proc_self_cgroup = dir("no-cgroup-file");
    s.paths.proc_self_fd = dir("no-fd-dir");
    s.paths.cgroup_root = dir("no-cgroup-root");
    s.clock = [clock_sec] { return clock_sec; };
    s.statfs = [](std::string_view path) {
        FsView v;
        v.error = "statfs " + std::string(path) + ": No such file or directory";
        return v;
    };
    return s;
}

} // namespace

// meminfo: the "<KEY>:" line's kB value in bytes; a missing key, a partial
// /proc/meminfo (no MemAvailable) and a non-numeric value are 0, as Go's
// strconv.ParseUint failure is.
TEST(SpaceSample, Meminfo) {
    EnginePaths paths;
    paths.proc_meminfo = reading("readings/meminfo");
    EXPECT_EQ(ws::meminfo("MemTotal", paths), 16702791680u);       // go-probe.out
    EXPECT_EQ(ws::meminfo("MemAvailable", paths), 10113580032u);
    EXPECT_EQ(ws::meminfo("SwapTotal", paths), 8589930496u);
    EXPECT_EQ(ws::meminfo("SwapFree", paths), 7516192768u);
    EXPECT_EQ(ws::meminfo("NoSuchKey", paths), 0u);
    paths.proc_meminfo = reading("readings/meminfo-partial");
    EXPECT_EQ(ws::meminfo("MemTotal", paths), 2048000000u);
    EXPECT_EQ(ws::meminfo("MemAvailable", paths), 0u);
    EXPECT_EQ(ws::meminfo("SwapTotal", paths), 0u);
    EXPECT_EQ(ws::meminfo("SwapFree", paths), 0u);
    paths.proc_meminfo = reading("readings/no-such-file");
    EXPECT_EQ(ws::meminfo("MemTotal", paths), 0u);
    // A value that does not parse: Go's meminfo returns what ParseUint gives
    // (kb stays 0) -- not the line's next field.
    const ws::test::TempDir dir;
    const std::string bad = dir("meminfo");
    std::ofstream(bad) << "MemTotal:      12kB\nMemAvailable: 12185 kB\n";
    paths.proc_meminfo = bad;
    EXPECT_EQ(ws::meminfo("MemTotal", paths), 0u);
    EXPECT_EQ(ws::meminfo("MemAvailable", paths), 12477440u);
}

// psiSomeAvg10: the "some avg10=" of the first such line; the cgroup's file
// wins over the host's; a missing cgroup file, a missing host file, and a
// line without a value read 0.
TEST(SpaceSample, PsiSomeAvg10) {
    EnginePaths paths;
    paths.proc_pressure_dir = reading("readings/pressure");
    EXPECT_EQ(ws::psi_some_avg10("", "memory", paths), 3.25);
    EXPECT_EQ(ws::psi_some_avg10("", "cpu", paths), 25.5);
    const ws::test::TempDir dir;
    std::filesystem::create_directories(dir("cg"));
    std::ofstream(dir("cg/memory.pressure")) << "some avg10=40.50 avg60=0.00 avg300=0.00 total=1\n";
    EXPECT_EQ(ws::psi_some_avg10(dir("cg"), "memory", paths), 40.5); // the cgroup's, not the host's
    EXPECT_EQ(ws::psi_some_avg10(dir("cg"), "cpu", paths), 25.5);    // no cgroup cpu file: the host's
    EXPECT_EQ(ws::psi_some_avg10(dir("no-such-cg"), "memory", paths), 3.25);
    paths.proc_pressure_dir = dir("no-pressure");
    EXPECT_EQ(ws::psi_some_avg10(dir("cg"), "memory", paths), 40.5);
    EXPECT_EQ(ws::psi_some_avg10(dir("no-such-cg"), "memory", paths), 0.0);
    std::ofstream(dir("cg/cpu.pressure")) << "full avg10=9.00\nsome avg10=\n";
    EXPECT_EQ(ws::psi_some_avg10(dir("cg"), "cpu", paths), 0.0);
}

// cgroupMemory: memory.max (0 for "max") and memory.current; a file that is
// missing on its own reads 0 and the other still reads.
TEST(SpaceSample, CgroupMemory) {
    const EnginePaths paths;
    auto [limit, current] = ws::cgroup_memory(reading("readings/cgroup-full"), paths);
    EXPECT_EQ(limit, 17179869184u);
    EXPECT_EQ(current, 524288000u);
    std::tie(limit, current) = ws::cgroup_memory(reading("readings/cgroup-max"), paths);
    EXPECT_EQ(limit, 0u); // "max"
    EXPECT_EQ(current, 1048576u);
    std::tie(limit, current) = ws::cgroup_memory(reading("readings/cgroup-partial"), paths);
    EXPECT_EQ(limit, 2147483648u);
    EXPECT_EQ(current, 0u);
    std::tie(limit, current) = ws::cgroup_memory(reading("readings/cgroup-none"), paths);
    EXPECT_EQ(limit, 0u);
    EXPECT_EQ(current, 0u);
    std::tie(limit, current) = ws::cgroup_memory("", paths);
    EXPECT_EQ(limit, 0u);
    EXPECT_EQ(current, 0u);
}

// psiSomeAvg10's Go syntax rules, through the function's own read of a
// cgroup's pressure file: the values are Go's (go-w9c.out, go-w9c-underscore.out,
// go-nan.out, go-psi6.out, go-psi7.out; recorded in
// tests/testdata/space-sample and printed by w9c_diff.cpp). The old reader --
// strtod after stripping '_' -- accepted "0x10" and "1_e3" and refused
// "0x_1p0", Go's opposite on all three.
TEST(SpaceSample, PsiSomeAvg10GoFloatSyntax) {
    const ws::test::TempDir dir;
    std::filesystem::create_directories(dir("cg"));
    EnginePaths paths;
    paths.proc_pressure_dir = dir("no-pressure");
    const auto value = [&](const std::string &token) {
        std::ofstream(dir("cg/memory.pressure")) << "some avg10=" << token << " avg60=0.00 avg300=0.00 total=1\n";
        return ws::psi_some_avg10(dir("cg"), "memory", paths);
    };
    // go-w9c.out: every one of these is a Go error, so the line has no value.
    for (const char *bad : {"0x10", "1_e3", "1__0", "_1", "1_", "1_.5", "1._5", "0x1p_2", "0x1.8_p1", "0xp1",
                            "1e+_3", "1,5", "", ".", "e3", "1e", "12x", "0x.p1", "0b101", "1.0.0", "0x1p",
                            "1e_3", ".5_", "_5", "0x__1p0", "0x1p_3", "1.5_e3", "+nan", "-nan", "-NaN"}) {
        EXPECT_EQ(value(bad), 0.0) << "Go refuses " << bad;
    }
    // The values Go reads back (go-w9c.out): a hexadecimal mantissa needs its
    // p, an underscore may begin it, a decimal one has no base prefix.
    EXPECT_EQ(value("0x_1p0"), 1.0);
    EXPECT_EQ(value("0x1_0p0"), 16.0);
    EXPECT_EQ(value("0x1_0.8p0"), 16.5);
    EXPECT_EQ(value("0x1p0"), 1.0);
    EXPECT_EQ(value("0X1P0"), 1.0);
    EXPECT_EQ(value("0x1p-2"), 0.25);
    EXPECT_EQ(value("0x1.8p1"), 3.0);
    EXPECT_EQ(value("0x1P+4"), 16.0);
    EXPECT_EQ(value("0x.8p0"), 0.5);
    EXPECT_EQ(value("1_000.5"), 1000.5);
    EXPECT_EQ(value("1_0e1_0"), 1e11);
    EXPECT_EQ(value("1.e3"), 1000.0);
    EXPECT_EQ(value("5."), 5.0);
    EXPECT_EQ(value(".5"), 0.5);
    EXPECT_EQ(value("-0.5"), -0.5);
    EXPECT_EQ(value("+2.5"), 2.5);
    EXPECT_EQ(value("1E-3"), 0.001);
    EXPECT_TRUE(std::isinf(value("infinity")) && value("infinity") > 0);
    EXPECT_TRUE(std::isinf(value("-Inf")) && value("-Inf") < 0);
    EXPECT_TRUE(std::isnan(value("NaN")));
}

// selfCgroup: the "0::" line joined onto /sys/fs/cgroup; "" when the file
// cannot be read or has no such line.
TEST(SpaceSample, SelfCgroup) {
    const ws::test::TempDir dir;
    EnginePaths paths;
    paths.cgroup_root = "/sys/fs/cgroup";
    paths.proc_self_cgroup = dir("cgroup");
    EXPECT_EQ(ws::self_cgroup(paths), "");
    std::ofstream(paths.proc_self_cgroup) << "1:name=systemd:/legacy\n";
    EXPECT_EQ(ws::self_cgroup(paths), ""); // no "0::" line
    std::ofstream(paths.proc_self_cgroup)
        << "0::/user.slice/user-1000.slice/user@1000.service/app.slice/overlayfs-pipeline.service\n";
    EXPECT_EQ(ws::self_cgroup(paths),
              "/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/app.slice/overlayfs-pipeline.service");
    std::ofstream(paths.proc_self_cgroup) << "1:name=systemd:/legacy\n0::/\n";
    EXPECT_EQ(ws::self_cgroup(paths), "/sys/fs/cgroup"); // filepath.Join cleans the "/"
    paths.cgroup_root = "/cg";
    std::ofstream(paths.proc_self_cgroup) << "0::/\n";
    EXPECT_EQ(ws::self_cgroup(paths), "/cg");
}

// fuseMounts: the mount table's " - fuse..." lines and mount_max from
// fuse.conf (default 1000): comments and trailing #-text stripped, the key
// trimmed, a bad value, a bad key or a missing mountinfo leaves the count or
// the limit as Go leaves them.
TEST(SpaceSample, FuseMounts) {
    const auto read = [](const std::string &fixture_name) {
        EnginePaths paths;
        paths.fuse_conf = reading(fixture_name + "/fuse.conf");
        paths.proc_self_mountinfo = reading(fixture_name + "/mountinfo");
        return ws::fuse_mounts(paths);
    };
    auto [count, limit] = read("fuse.conf");
    EXPECT_EQ(count, 10); // go-probe.out: this host's table plus two synthetic mounts
    EXPECT_EQ(limit, 2500); // "# mount_max = 3000" above it is a comment
    std::tie(count, limit) = read("fuse-default");
    EXPECT_EQ(count, 2);
    EXPECT_EQ(limit, 1000);
    std::tie(count, limit) = read("fuse-comment");
    EXPECT_EQ(limit, 750); // "mount_max = 750 # raised ..."
    std::tie(count, limit) = read("fuse-bad");
    EXPECT_EQ(limit, 1000); // "twelve" does not parse
    std::tie(count, limit) = read("fuse-zero");
    EXPECT_EQ(limit, 0);
    std::tie(count, limit) = read("fuse-key-padded");
    EXPECT_EQ(limit, 42);
    std::tie(count, limit) = read("fuse-equals-later");
    EXPECT_EQ(limit, 8); // "x=mount_max=7" is not the key mount_max
    std::tie(count, limit) = read("fuse-no-mountinfo");
    EXPECT_EQ(count, 0);
    EXPECT_EQ(limit, 2500);
}

// Atoi is 64-bit in Go (go-w9c.out): mount_max and pids.current carry
// 3000000000, and only the int64 bounds are out of range. The old 32-bit
// reader refused 3000000000, leaving mount_max at go's default 1000.
TEST(SpaceSample, AtoiIs64Bit) {
    const auto limit_of = [](const std::string &text) {
        const ws::test::TempDir dir;
        std::ofstream(dir("fuse.conf")) << text;
        std::ofstream(dir("mountinfo")) << "";
        EnginePaths paths;
        paths.fuse_conf = dir("fuse.conf");
        paths.proc_self_mountinfo = dir("mountinfo");
        return ws::fuse_mounts(paths).second;
    };
    EXPECT_EQ(limit_of("mount_max=3000000000\n"), 3000000000);
    EXPECT_EQ(limit_of("mount_max=-3000000000\n"), -3000000000);
    EXPECT_EQ(limit_of("mount_max=9223372036854775807\n"), std::numeric_limits<int64_t>::max());
    EXPECT_EQ(limit_of("mount_max=9223372036854775808\n"), 1000); // Go: out of range
    EXPECT_EQ(limit_of("mount_max=-9223372036854775808\n"), std::numeric_limits<int64_t>::min());
    EXPECT_EQ(limit_of("mount_max=-9223372036854775809\n"), 1000); // out of range
    EXPECT_EQ(limit_of("mount_max=+7\n"), 7);
    EXPECT_EQ(limit_of("mount_max=007\n"), 7);
    EXPECT_EQ(limit_of("mount_max=0x10\n"), 1000); // Go: invalid syntax
    EXPECT_EQ(limit_of("mount_max=3 000\n"), 1000);

    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    std::filesystem::create_directories(dir("svc"));
    std::ofstream(dir("svc/pids.current")) << "3000000000\n";
    const SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, dir("svc"), s);
    EXPECT_EQ(sample.procs, 3000000000);
}

// statfs's FsView::error is Go's "statfs %s: %v" of unix.Statfs: the bare
// strerror text, lowercase and without "(os error N)" (go-w9c-err.out). Go
// computes it; this case runs the host's statfs itself and compares.
TEST(SpaceSample, StatfsErrorIsGosText) {
    const Sampler s = Sampler::on_this_host();
    const ws::test::TempDir dir;
    // No device, so no FsView: ask the sampler's statfs the way the sample would.
    const FsView v = s.statfs("/no-such-path-w9c");
    EXPECT_EQ(v.error, "statfs /no-such-path-w9c: no such file or directory");
    const FsView not_dir = s.statfs("/proc/self/cgroup/x");
    EXPECT_EQ(not_dir.error, "statfs /proc/self/cgroup/x: not a directory");
    std::error_code ec;
    std::filesystem::create_directory_symlink(dir("b"), dir("a"), ec);
    std::filesystem::create_directory_symlink(dir("a"), dir("b"), ec);
    const FsView loop = s.statfs(dir("a"));
    EXPECT_EQ(loop.error, "statfs " + dir("a") + ": too many levels of symbolic links");
}

// deviceOf and the sample's filesystem list: enginePaths' order, no path
// without a device, and every path on a device already seen appended to that
// FsView's Paths (one FsView per filesystem, Paths in order); statfs is called
// once, for the first path of each filesystem, with the first path's name.
TEST(SpaceSample, EnginePathsAndSharedFilesystems) {
    EXPECT_EQ(ws::engine_paths("/s/root", "/s/state", "", {}),
              (std::vector<std::string>{"/s/root", "/s/state"}));
    EXPECT_EQ(ws::engine_paths("/s/root", "/s/state", "/s/projects", {"/p/a.yaml", "", "/p/b.yaml"}),
              (std::vector<std::string>{"/s/root", "/s/state", "/s/projects", "/p/a.yaml", "/p/b.yaml"}));

    ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    std::vector<std::string> statfs_calls;
    s.stat_device = [](std::string_view path) -> std::optional<uint64_t> {
        if (path == "/gone") {
            return std::nullopt; // deviceOf: stat failed
        }
        if (path == "/a" || path == "/c" || path == "/d") {
            return 10;
        }
        return 20;
    };
    s.statfs = [&statfs_calls](std::string_view path) -> FsView {
        statfs_calls.push_back(std::string(path));
        FsView v;
        v.size = path == "/a" ? 1000 : 4000;
        v.free = path == "/a" ? 250 : 900;
        v.inodes = path == "/a" ? 1000 : 300;
        v.free_inodes = path == "/a" ? 990 : 290;
        return v;
    };
    const SpaceSample sample = ws::take_space_sample({"/a", "/gone", "/b", "/c", "/d"}, "", kNoQuota, "", s);
    ASSERT_EQ(sample.filesystems.size(), 2u);
    EXPECT_EQ(sample.filesystems[0].dev, 10u);
    EXPECT_EQ(sample.filesystems[0].paths, (std::vector<std::string>{"/a", "/c", "/d"}));
    EXPECT_EQ(sample.filesystems[0].size, 1000u);
    EXPECT_EQ(sample.filesystems[0].free, 250u);
    EXPECT_EQ(sample.filesystems[0].inodes, 1000u);
    EXPECT_EQ(sample.filesystems[0].free_inodes, 990u);
    EXPECT_TRUE(sample.filesystems[0].error.empty());
    EXPECT_EQ(sample.filesystems[1].dev, 20u);
    EXPECT_EQ(sample.filesystems[1].paths, (std::vector<std::string>{"/b"}));
    EXPECT_EQ(sample.filesystems[1].size, 4000u);
    EXPECT_EQ(sample.fs(20)->free, 900u);
    EXPECT_EQ(statfs_calls, (std::vector<std::string>{"/a", "/b"}));
}

// The whole sample from fixtures and arguments fills what sampleSpace fills
// over a host without MemAvailable: the source is "" and MemTotal still sets
// memory's thresholds (Go clears MemSource on a 0 headroom, memory_short then
// reads false), a missing /proc/self/cgroup leaves the daemon memory 0, PSI
// and the other readings stay the fixtures'.
TEST(SpaceSample, TakeSpaceSampleFromFixtures) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.paths.proc_meminfo = reading("readings/meminfo-partial");
    const SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.at, "2025-12-14T05:20:00Z"); // Go: time.RFC3339, no fraction
    EXPECT_EQ(sample.at.find('.'), std::string::npos) << "a fraction (audit.cpp's now_rfc3339) reached the sample";
    EXPECT_EQ(sample.mem_headroom, 0u);
    EXPECT_EQ(sample.mem_source, "");
    EXPECT_EQ(sample.mem_size, 2048000000u);
    EXPECT_EQ(sample.memory().low, 204800000u);
    EXPECT_FALSE(sample.memory_short());
    EXPECT_EQ(sample.daemon_mem_max, 0u); // no /proc/self/cgroup
    EXPECT_EQ(sample.daemon_mem_current, 0u);
    EXPECT_EQ(sample.psi_mem, 3.25); // no service cgroup: the host's pressure files
    EXPECT_EQ(sample.psi_cpu, 25.5);
    EXPECT_EQ(sample.swap_used, 0u); // no SwapFree in this file: SwapTotal - min(total, 0)
    EXPECT_EQ(sample.fds, 0); // no /proc/self/fd
    EXPECT_EQ(sample.procs, 0); // no cgroup
    EXPECT_EQ(sample.fuse_mounts, 2);
    EXPECT_EQ(sample.fuse_mount_max, 1000);
    EXPECT_TRUE(sample.filesystems.empty());

    // With MemAvailable: headroom and its source, PSI from the service
    // cgroup's files when it has them and the host's when it has not, pids.
    s.paths.proc_meminfo = reading("readings/meminfo");
    std::filesystem::create_directories(dir("svc"));
    std::ofstream(dir("svc/memory.pressure")) << "some avg10=44.00\n";
    std::ofstream(dir("svc/pids.current")) << "12\n";
    const SpaceSample full = ws::take_space_sample({}, "", kNoQuota, dir("svc"), s);
    EXPECT_EQ(full.mem_headroom, 10113580032u);
    EXPECT_EQ(full.mem_source, "MemAvailable");
    EXPECT_EQ(full.mem_size, 16702791680u);
    EXPECT_EQ(full.psi_mem, 44.0);
    EXPECT_EQ(full.psi_cpu, 25.5); // no svc/cpu.pressure: the host's
    EXPECT_EQ(full.procs, 12);
    EXPECT_EQ(full.swap_used, 8589930496u - 7516192768u);
}

// An unreadable /proc/meminfo is no memory source either: both readings 0.
TEST(SpaceSample, MeminfoMissing) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.paths.proc_meminfo = reading("readings/no-such-file");
    const SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.mem_source, "");
    EXPECT_EQ(sample.mem_size, 0u);
    EXPECT_EQ(sample.memory().low, 0u);
}

// selfCgroup feeding the daemon's memory (the shell calls selfCgroup though
// cgroup_root, here a fixture directory): cgroupMemory reads memory.max and
// memory.current there, "max" alone leaves the limit 0.
TEST(SpaceSample, DaemonCgroupFromSelfCgroup) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.paths.proc_self_cgroup = dir("cgroup");
    s.paths.cgroup_root = reading("readings");
    std::ofstream(s.paths.proc_self_cgroup) << "0::/cgroup-full\n";
    SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.daemon_mem_max, 17179869184u);
    EXPECT_EQ(sample.daemon_mem_current, 524288000u);
    EXPECT_EQ(sample.procs, 0); // service cgroup empty: selfCgroup's pids.current is absent
    std::ofstream(s.paths.proc_self_cgroup) << "0::/cgroup-max\n";
    sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.daemon_mem_max, 0u);
    EXPECT_EQ(sample.daemon_mem_current, 1048576u);
    // An empty service cgroup and a selfCgroup that names one with pids: Go
    // reads Procs there.
    s.paths.cgroup_root = dir("cg");
    std::filesystem::create_directories(dir("cg/leaf"));
    std::ofstream(dir("cg/leaf/pids.current")) << "7\n";
    std::ofstream(s.paths.proc_self_cgroup) << "0::/leaf\n";
    sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.procs, 7);
}

// The filesystem of a temporary directory: statfs's bytes and inodes, and two
// paths on it share one FsView (both in Paths, in order).
TEST(SpaceSample, ThisHostFilesystems) {
    const Sampler s = Sampler::on_this_host();
    const ws::test::TempDir dir;
    ASSERT_TRUE(std::filesystem::create_directories(dir("sub")));
    const SpaceSample sample = ws::take_space_sample({dir.path(), dir.path(), dir("sub")}, "", kNoQuota, "", s);
    ASSERT_EQ(sample.filesystems.size(), 1u) << "one temporary directory is one filesystem";
    const FsView &v = sample.filesystems[0];
    EXPECT_GT(v.size, 0u);
    EXPECT_GT(v.inodes, 0u);
    EXPECT_LE(v.free, v.size);
    EXPECT_TRUE(v.error.empty());
    // Go appends every engine path, a repeated one too.
    EXPECT_EQ(v.paths, (std::vector<std::string>{dir.path(), dir.path(), dir("sub")}));
}

// On this host: the readings are this host's, At is now in RFC3339 seconds.
TEST(SpaceSample, ThisHost) {
    const Sampler s = Sampler::on_this_host();
    const SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.at.size(), 20u);
    EXPECT_EQ(sample.at.back(), 'Z');
    EXPECT_EQ(sample.at.find('.'), std::string::npos);
    EXPECT_EQ(sample.mem_size, ws::meminfo("MemTotal", s.paths));
    EXPECT_NE(sample.mem_size, 0u);
    EXPECT_EQ(sample.mem_source, sample.mem_headroom == 0 ? "" : "MemAvailable");
    EXPECT_GT(sample.fds, 0);
    EXPECT_GE(sample.fuse_mount_max, 0);
    // The daemon's own cgroup is this process's: the limit is the sample's (a
    // "max" reads 0), and memory.current is between the two reads.
    const std::string cg = ws::self_cgroup(s.paths);
    const auto [limit, current] = ws::cgroup_memory(cg, s.paths);
    EXPECT_EQ(limit, sample.daemon_mem_max);
    // memory.current at the sample is not visible afterwards on a "max"; the
    // sample's value here is either 0 (unreadable) or a change from now.
    (void)current;
}

// The store's filesystem carries measure's quota branch: with user_quota=off
// the sample is the statfs reading, and the sampler never asks the quota
// reads; with a required quota that answers, the filesystem shows the limit
// and the usage and its free becomes Go's headroom.available(), which here is
// the smaller quota remainder rather than the statfs reading.
TEST(SpaceSample, StoreQuotaOnTheStoresFilesystem) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.stat_device = [](std::string_view path) {
        return std::optional<uint64_t>(path == "/s" ? 10 : 20);
    };
    s.statfs = [](std::string_view path) {
        FsView v;
        v.size = 4096;
        v.free = 3000;
        v.inodes = 100;
        v.free_inodes = 50;
        (void)path;
        return v;
    };
    int quota_reads = 0;
    s.quota.mount_has_quota = [&quota_reads](std::string_view) -> std::expected<bool, std::string> {
        ++quota_reads;
        return true;
    };
    s.quota.user_quota = [&quota_reads](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        ++quota_reads;
        return std::make_pair(uint64_t{2048}, uint64_t{512});
    };
    s.quota.uid = [] { return 1000u; };

    SpaceSample off = ws::take_space_sample({"/s", "/t"}, "/s", kNoQuota, "", s);
    ASSERT_EQ(off.filesystems.size(), 2u);
    EXPECT_FALSE(off.filesystems[0].quota);
    EXPECT_EQ(off.filesystems[0].free, 3000u);
    EXPECT_EQ(quota_reads, 0) << "user_quota=off read the quota";

    const SpaceSample required =
        ws::take_space_sample({"/s", "/t"}, "/s", QuotaSettings{"required", 0}, "", s);
    const FsView &store = required.filesystems[0];
    EXPECT_TRUE(store.quota);
    EXPECT_EQ(store.quota_limit, 2048u);
    EXPECT_EQ(store.quota_used, 512u);
    EXPECT_EQ(store.free, 1536u) << "Go's sampleSpace sets Free to min(f_bavail, limit-used)";
    EXPECT_TRUE(store.error.empty());
    // Only the store's filesystem is measured (Go: path == cfg.Root).
    EXPECT_FALSE(required.filesystems[1].quota);
    EXPECT_EQ(required.filesystems[1].free, 3000u);

    // A required quota that cannot be read fails the store's FsView closed.
    s.quota.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::unexpected(std::string("quotactl_fd: quota not enabled (ESRCH)"));
    };
    const SpaceSample failed =
        ws::take_space_sample({"/s"}, "/s", QuotaSettings{"required", 0}, "", s);
    ASSERT_EQ(failed.filesystems.size(), 1u);
    EXPECT_FALSE(failed.filesystems[0].quota);
    EXPECT_EQ(failed.filesystems[0].error,
              "space check: read user quota of uid 1000 on /s (user_quota=required): quotactl_fd: quota not "
              "enabled (ESRCH)");

    // A root that is not among the paths measures nothing, as Go's loop does.
    const SpaceSample elsewhere =
        ws::take_space_sample({"/t"}, "/s", QuotaSettings{"required", 0}, "", s);
    ASSERT_EQ(elsewhere.filesystems.size(), 1u);
    EXPECT_TRUE(elsewhere.filesystems[0].error.empty());
}

// The two checked-quota cases Go's headroom.available() decides
// (space.go:27-38), through the sampler: (a) limit > 0 with the quota's
// remainder above the filesystem's f_bavail gives Free = f_bavail, and
// (b) limit == 0 (an accounting-only quota) gives Free = f_bavail too, not 0.
// statfs's f_bavail is 3000; the wanted Free values are Go's own, printed by
// a probe of headroom.available and sampleSpace's step (go-probe.log: free=3000
// for both, and 1536 for the case the other test covers).
TEST(SpaceSample, CheckedQuotaFreeIsGoHeadroom) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.stat_device = [](std::string_view) { return std::optional<uint64_t>(10); };
    s.statfs = [](std::string_view) {
        FsView v;
        v.size = 4096;
        v.free = 3000;
        v.inodes = 100;
        v.free_inodes = 50;
        return v;
    };
    s.quota.mount_has_quota = [](std::string_view) -> std::expected<bool, std::string> { return true; };
    s.quota.uid = [] { return 1000u; };

    // (a) limit-used = 488000 > f_bavail = 3000.
    s.quota.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{1000000}, uint64_t{512000});
    };
    const FsView big = ws::take_space_sample({"/s"}, "/s", QuotaSettings{"required", 0}, "", s).filesystems.at(0);
    EXPECT_TRUE(big.quota);
    EXPECT_EQ(big.quota_limit, 1000000u);
    EXPECT_EQ(big.quota_used, 512000u);
    EXPECT_EQ(big.free, 3000u) << "Go Free = min(f_bavail, limit-used) = f_bavail";

    // (b) limit == 0: checked, unlimited, Free = f_bavail.
    s.quota.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{0}, uint64_t{512});
    };
    const FsView unlimited = ws::take_space_sample({"/s"}, "/s", QuotaSettings{"required", 0}, "", s).filesystems.at(0);
    EXPECT_TRUE(unlimited.quota) << "a limit-0 quota is still checked";
    EXPECT_EQ(unlimited.quota_limit, 0u);
    EXPECT_EQ(unlimited.quota_used, 512u);
    EXPECT_EQ(unlimited.free, 3000u) << "Go Free = f_bavail when the limit is 0, not 0";

    // auto reaches the same branch when the mount carries a quota option.
    s.quota.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{1000000}, uint64_t{512000});
    };
    const FsView auto_view = ws::take_space_sample({"/s"}, "/s", QuotaSettings{"auto", 0}, "", s).filesystems.at(0);
    EXPECT_TRUE(auto_view.quota);
    EXPECT_EQ(auto_view.free, 3000u);
}

// user_quota=auto that finds no usrquota: measure's checked branch does not
// run, so Free stays the statfs reading -- Go's another-branch, measured
// 2026-12-16 on a /dev/shm store: Free = f_bavail exactly, quota=false
// (go-w9c.out line "w9c shmSample", and w9c_diff.cpp runs the same on C++).
// The header once claimed Go's Free was 0 here; it is f_bavail.
//
// The statfs reading is injected (3000, as the sibling quota cases inject), so
// the property is "the sample's Free is the one statfs answer the sample was
// built from". It used to call statfs a second time beside the sample, on the
// test's temporary directory, and compare the two numbers: anything writing
// that filesystem between the reads moved f_bavail and failed the case while
// the code was right.
TEST(SpaceSample, UncheckedQuotaKeepsStatfsFree) {
    Sampler s = Sampler::on_this_host(); // replaced below: statfs is injected
    int statfs_calls = 0;
    s.stat_device = [](std::string_view) { return std::optional<uint64_t>(10); };
    s.statfs = [&statfs_calls](std::string_view path) {
        EXPECT_EQ(path, "/s") << "the store is the path sampled";
        ++statfs_calls;
        FsView v;
        v.size = 4096;
        v.free = 3000;
        v.inodes = 100;
        v.free_inodes = 50;
        return v;
    };
    int quota_reads = 0;
    s.quota.mount_has_quota = [&quota_reads](std::string_view) -> std::expected<bool, std::string> {
        ++quota_reads;
        return false; // no usrquota on the mount
    };
    s.quota.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        ADD_FAILURE() << "an unchecked quota read the user quota";
        return std::make_pair(uint64_t{0}, uint64_t{0});
    };
    s.quota.uid = [] { return 1000u; };
    const SpaceSample sample = ws::take_space_sample({"/s"}, "/s", QuotaSettings{"auto", 0}, "", s);
    ASSERT_EQ(sample.filesystems.size(), 1u);
    const FsView &v = sample.filesystems[0];
    EXPECT_EQ(quota_reads, 1);
    EXPECT_EQ(statfs_calls, 1) << "the sample reads each filesystem's statfs once";
    EXPECT_FALSE(v.quota);
    EXPECT_EQ(v.quota_limit, 0u);
    EXPECT_EQ(v.quota_used, 0u);
    EXPECT_EQ(v.free, 3000u) << "Go's Free is the statfs reading when the quota is not checked";
    EXPECT_TRUE(v.error.empty());
}

// fds is Go's len(os.ReadDir("/proc/self/fd")): the directories' entries
// without "." and "..", the directory's own descriptor included (go-w9c-fd.out:
// Go counted 7 where ::readdir, leaking its handle, said 6, 7 and 8 in
// successive rounds). A plain directory's count is exact; a descriptor leak or
// the ".." entries would make it drift.
TEST(SpaceSample, FdsCountsGoReadDir) {
    const ws::test::TempDir dir;
    std::filesystem::create_directories(dir("d"));
    for (const char *name : {"a", "b", "c", "d", "e"}) {
        std::ofstream(dir(std::string("d/") + name)) << "";
    }
    Sampler s = fixture_sampler(dir);
    s.paths.proc_self_fd = dir("d");
    const int64_t first = ws::take_space_sample({}, "", kNoQuota, "", s).fds;
    EXPECT_EQ(first, 5);
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(ws::take_space_sample({}, "", kNoQuota, "", s).fds, first) << "the count drifted";
    }
    s.paths.proc_self_fd = dir("no-such-dir");
    EXPECT_EQ(ws::take_space_sample({}, "", kNoQuota, "", s).fds, 0); // Go leaves FDs 0
}

// An empty service cgroup: Go still computes selfCgroup() and reads the host's
// pressure files there (go-psi6.out: with a memory.pressure of 7.77 in the cwd
// Go returned the host's 0, because `if cg == "" || err != nil` throws the
// relative reading away; a memory.pressure under a relative cgroup "svc" was
// read instead). A non-empty cgroup is not "": its own file is read.
TEST(SpaceSample, EmptyServiceCgroupReadsTheHostPressure) {
    const ws::test::TempDir dir;
    Sampler s = fixture_sampler(dir);
    s.paths.proc_pressure_dir = reading("readings/pressure");
    s.paths.proc_self_cgroup = dir("no-cgroup-file"); // selfCgroup stays ""
    SpaceSample sample = ws::take_space_sample({}, "", kNoQuota, "", s);
    EXPECT_EQ(sample.psi_mem, 3.25); // the host's fixture, not 0
    EXPECT_EQ(sample.psi_cpu, 25.5);
    // A cgroup of "." is not empty: its pressure file is the cwd's, which the
    // fixture directory does not have, so the host's file answers.
    std::filesystem::create_directories(dir("cg"));
    std::ofstream(dir("cg/memory.pressure")) << "some avg10=9.5 avg60=0.00\n";
    sample = ws::take_space_sample({}, "", kNoQuota, dir("cg"), s);
    EXPECT_EQ(sample.psi_mem, 9.5);
}

