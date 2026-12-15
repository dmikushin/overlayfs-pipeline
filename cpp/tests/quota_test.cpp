// SPDX-License-Identifier: GPL-2.0-or-later
//
// The user-quota measure (core/quota.cpp) against Go's quota readers and
// decisions of internal/engine/space.go (quotaInMountinfo, interpretQuota,
// measure's quota branch) and durable.go:quotaState. The cases of
// TestQuotaInMountinfo and TestInterpretQuota of internal/engine/unit_test.go
// are ported with their inputs; the rest of Go's cases there (quotaState) are
// not: this slice ports only the reads and the branch. The wanted sentences
// are the ones in that source, not a reading of the C++.
//
// The decides cases drive measure_quota and quota_state through an injected
// reader (QuotaReads), so they need no quota-enabled filesystem. The syscall a
// real read goes through (sysx::quotactl_fd_getquota) is untested here: a
// filesystem mounted with usrquota, and a quota to read on it, are the host's
// to provide. OnThisHostQuotaReadIsGoError reads this host's own reply, which
// must be either a limit or the ESRCH sentence, and never a success with
// nothing in it.

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/path_util.hpp"
#include "core/quota.hpp"
#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL: wscore_control path is required"
#endif

namespace {

using ws::IfDqblk;
using ws::QuotaObservation;
using ws::QuotaReads;
using ws::QuotaSettings;

/// Synthetic /proc/self/mountinfo lines (unit_test.go's const mountinfo):
/// id parent major:minor root mountpoint mount-options [optional...] -
/// fstype source super-options.
constexpr std::string_view kMountinfo =
    "21 1 0:20 / /dev/shm rw,nosuid,nodev shared:3 - tmpfs tmpfs rw,inode64,usrquota\n"
    "22 1 8:1 / /data rw,relatime,usrquota shared:4 master:1 - ext4 /dev/sda1 rw\n"
    "23 1 8:2 / /plain rw,relatime shared:5 - ext4 /dev/sda2 rw,quota_not_an_option\n"
    "24 1 8:3 / /jq rw - ext4 /dev/sda3 rw,usrjquota=aquota.user,jqfmt=vfsv1\n"
    "25 1 8:4 / /noopt rw - ext4 /dev/sda4 rw\n"
    "26 1 8:5 / /broken rw shared:6\n";

/// Reads that fail when used: a case that reaches them by mistake fails as an
/// unexpected sentence, not as a crash.
struct Captured {
    int code = 127;
    std::string text;
};

QuotaReads unused_reads() {
    QuotaReads r;
    r.mount_has_quota = [](std::string_view) -> std::expected<bool, std::string> {
        return std::unexpected(std::string("mount_has_quota called"));
    };
    r.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::unexpected(std::string("user_quota called"));
    };
    r.uid = [] { return uint32_t{4242}; };
    return r;
}

Captured run_quota_command(const std::vector<std::string> &args) {
    int pipefd[2] = {-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        return {127, "pipe"};
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        std::vector<char *> argv{const_cast<char *>(WS_CONTROL)};
        for (const std::string &arg : args) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string text;
    char buffer[4096];
    for (;;) {
        const ssize_t read = ::read(pipefd[0], buffer, sizeof(buffer));
        if (read <= 0) {
            break;
        }
        text.append(buffer, static_cast<std::size_t>(read));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), text};
}

} // namespace

TEST(Slog, TextHandlerQuoteMatchesGoProbe) {
    const std::vector<std::pair<std::string, std::string>> attrs{{"tab", "a\tb"}, {"cr", "a\rb"},
                                                                  {"control", std::string({'a', '\x01', 'b'})},
                                                                  {"delete", std::string({'a', '\x7f', 'b'})},
                                                                  {"invalid", std::string({'a', static_cast<char>(0xff), 'b'})}};
    const std::string line = ws::slog_text_line("message", attrs);
    EXPECT_NE(line.find("msg=message"), std::string::npos) << line;
    EXPECT_NE(line.find("tab=\"a\\tb\""), std::string::npos) << line;
    EXPECT_NE(line.find("cr=\"a\\rb\""), std::string::npos) << line;
    EXPECT_NE(line.find("control=\"a\\x01b\""), std::string::npos) << line;
    EXPECT_NE(line.find(std::string({'d', 'e', 'l', 'e', 't', 'e', '=', 'a', '\x7f', 'b'})), std::string::npos) << line;
    EXPECT_NE(line.find("invalid=\"a\\xffb\""), std::string::npos) << line;
}

TEST(QuotaMount, OperatorCommandMatchesGoHostCases) {
    const Captured enabled = run_quota_command({"check-quota-mount", "/dev/shm"});
    EXPECT_EQ(enabled.code, 0);
    EXPECT_EQ(enabled.text, "");

    const Captured disabled = run_quota_command({"check-quota-mount", "/home/marcusmae"});
    EXPECT_EQ(disabled.code, 1);
    EXPECT_EQ(disabled.text,
              "check-quota-mount: /home/marcusmae is not mounted with usrquota, so the service's quota cannot be applied "
              "(setquota fails) and every build would be refused with 75; add this line to /etc/fstab and remount "
              "/home/marcusmae (mount -o remount /home/marcusmae):\n"
              "/dev/sdh5:/dev/nvme0n1p4:/dev/sdd1:/dev/sdf1:/dev/sdg1:/dev/sde1:/dev/sdc1:/dev/sdb1:/dev/sda1 / bcachefs "
              "noatime,usrquota 0 0\n");

    const Captured run = run_quota_command({"check-quota-mount", "/run"});
    EXPECT_EQ(run.code, 1);
    EXPECT_EQ(run.text,
              "check-quota-mount: /run is not mounted with usrquota, so the service's quota cannot be applied (setquota "
              "fails) and every build would be refused with 75; tmpfs cannot enable usrquota by a remount (the kernel "
              "refuses), so it must be among the options /run is mounted with: put this line in /etc/fstab (or the option "
              "in its mount unit's Options=); it takes effect at its next mount, for /dev/shm the next boot (systemd itself "
              "mounts /dev/shm with usrquota when the kernel supports tmpfs quotas):\n"
              "run /run tmpfs nosuid,nodev,relatime,mode=755,inode64,huge=advise,usrquota 0 0\n");

    const Captured dev = run_quota_command({"check-quota-mount", "/dev"});
    EXPECT_EQ(dev.code, 1);
    EXPECT_EQ(dev.text,
              "check-quota-mount: /dev is not mounted with usrquota, so the service's quota cannot be applied (setquota "
              "fails) and every build would be refused with 75; add this line to /etc/fstab and remount /dev (mount -o "
              "remount /dev):\n"
              "dev /dev devtmpfs nosuid,relatime,size=264069732k,nr_inodes=66017433,mode=755,inode64,huge=advise,usrquota "
              "0 0\n");

    const std::string absent = "/home/marcusmae/scratch/overlayfs-pipeline/swarm/qmount/nope";
    const Captured missing = run_quota_command({"check-quota-mount", absent});
    EXPECT_EQ(missing.code, 1);
    EXPECT_TRUE(missing.text.ends_with(" level=ERROR msg=\"check-quota-mount: read the mount options of " + absent +
                                       ": no such file or directory\" component=workspaced exit=1\n"))
        << missing.text;

    const Captured bad = run_quota_command({"check-quota-mount"});
    EXPECT_EQ(bad.code, 2);
    EXPECT_TRUE(bad.text.ends_with(" level=ERROR msg=\"check-quota-mount PATH\" component=workspaced exit=2\n")) << bad.text;
}

// unit_test.go TestQuotaInMountinfo.
TEST(Quota, QuotaInMountinfo) {
    for (const auto &[id, want] :
         std::vector<std::pair<std::string, bool>>{{"21", true}, {"22", true}, {"23", false}, {"24", true}, {"25", false}}) {
        const auto got = ws::quota_in_mountinfo(kMountinfo, id);
        ASSERT_TRUE(got.has_value()) << "mount " << id << ": " << got.error();
        EXPECT_EQ(*got, want) << "mount " << id;
    }
    const auto missing = ws::quota_in_mountinfo(kMountinfo, "99");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), "mount id 99 not found in /proc/self/mountinfo");
    const std::string malformed = std::string(kMountinfo) + "27 1 8:6 / /x rw a b c d - \n";
    const auto bad = ws::quota_in_mountinfo(malformed, "27");
    ASSERT_FALSE(bad.has_value()) << "a malformed line must be an error, not false";
    EXPECT_EQ(bad.error(), "malformed mountinfo line for mount id 27: \"27 1 8:6 / /x rw a b c d - \"");
}

// unit_test.go TestInterpretQuota, case by case.
TEST(Quota, InterpretQuota) {
    const uint32_t valid = 63;
    struct Case {
        const char *name;
        IfDqblk q;
        uint64_t limit;
        uint64_t used;
        bool fails;
        const char *why; // the error text when it fails
    };
    IfDqblk tmpfs;
    tmpfs.b_hard_limit = 211288566;
    tmpfs.b_soft_limit = 211288566;
    tmpfs.cur_space = 174592524288;
    tmpfs.valid = valid;
    IfDqblk zeroed;
    zeroed.valid = valid;
    IfDqblk no_limits;
    no_limits.b_hard_limit = 10;
    no_limits.cur_space = 5;
    no_limits.valid = 8;
    IfDqblk unlimited;
    unlimited.cur_space = 4096;
    unlimited.valid = valid;
    IfDqblk soft_below;
    soft_below.b_hard_limit = 100;
    soft_below.b_soft_limit = 60;
    soft_below.cur_space = 1;
    soft_below.valid = valid;
    IfDqblk soft_only;
    soft_only.b_soft_limit = 60;
    soft_only.cur_space = 1;
    soft_only.valid = valid;
    const std::vector<Case> cases = {
        {"tmpfs reading measured on this host", tmpfs, uint64_t{211288566} * 1024, 174592524288, false, ""},
        {"zeroed reply measured on bcachefs", zeroed, 0, 0, true,
         "quotactl_fd: reply has no limits and no accounted space; quota accounting is not active on this "
         "filesystem"},
        {"no valid block limits", no_limits, 0, 0, true, "quotactl_fd: reply lacks block limits or space (valid=8)"},
        {"unlimited with accounting", unlimited, 0, 4096, false, ""},
        {"soft below hard wins", soft_below, 60 * 1024, 1, false, ""},
        {"soft only", soft_only, 60 * 1024, 1, false, ""},
    };
    for (const Case &c : cases) {
        const auto got = ws::interpret_quota(c.q);
        if (c.fails) {
            EXPECT_FALSE(got.has_value()) << c.name;
            if (!got) {
                EXPECT_EQ(got.error(), c.why) << c.name;
            }
            continue;
        }
        ASSERT_TRUE(got.has_value()) << c.name << ": " << got.error();
        EXPECT_EQ(got->first, c.limit) << c.name;
        EXPECT_EQ(got->second, c.used) << c.name;
    }
}

// measure's quota branch: user_quota=off never runs it; auto asks the mount
// and reads the quota only when it carries a quota option.
TEST(Quota, MeasureDecidesWhetherToCheck) {
    QuotaReads reads = unused_reads();
    const QuotaObservation off = ws::measure_quota(QuotaSettings{"off", 0}, "/p/backend", 3000, reads);
    EXPECT_FALSE(off.checked);
    EXPECT_TRUE(off.error.empty());

    for (const bool enabled : {false, true}) {
        QuotaReads auto_reads = unused_reads();
        auto_reads.mount_has_quota = [enabled](std::string_view) -> std::expected<bool, std::string> { return enabled; };
        auto_reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
            return std::make_pair(uint64_t{100 << 20}, uint64_t{1 << 20});
        };
        const QuotaObservation auto_obs = ws::measure_quota(QuotaSettings{"auto", 0}, "/p/backend", 3000, auto_reads);
        ASSERT_TRUE(auto_obs.error.empty());
        EXPECT_EQ(auto_obs.checked, enabled);
        if (enabled) {
            EXPECT_EQ(auto_obs.limit, 100u << 20);
            EXPECT_EQ(auto_obs.used, 1u << 20);
            // f_bavail 3000 is below the quota's remainder, so Go's Free is
            // f_bavail (CheckedQuotaFreeFollowsGoHeadroom covers the rest).
            EXPECT_EQ(auto_obs.available, 3000u);
        }
    }

    // auto: an unreadable mount is the check's failure, not "no quota".
    reads.mount_has_quota = [](std::string_view) -> std::expected<bool, std::string> {
        return std::unexpected(std::string("open /proc/self/mountinfo: No such file or directory (os error 2)"));
    };
    const QuotaObservation inspect = ws::measure_quota(QuotaSettings{"auto", 0}, "/p/backend", 3000, reads);
    EXPECT_FALSE(inspect.checked);
    EXPECT_FALSE(inspect.refusal);
    EXPECT_EQ(inspect.error,
              "space check: inspect mount options of /p/backend: open /proc/self/mountinfo: No such file or "
              "directory (os error 2)");
}

// measure's branch, required: a read that fails is an error naming the uid,
// the root, the mode and the read's own text (Go's %w).
TEST(Quota, MeasureRequiredReadFailure) {
    QuotaReads reads = unused_reads();
    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::unexpected(std::string("quotactl_fd: quota not enabled (ESRCH)"));
    };
    const QuotaObservation obs = ws::measure_quota(QuotaSettings{"required", 0}, "/p/backend", 3000, reads);
    EXPECT_FALSE(obs.checked);
    EXPECT_FALSE(obs.refusal);
    EXPECT_EQ(obs.error, "space check: read user quota of uid 4242 on /p/backend (user_quota=required): "
                         "quotactl_fd: quota not enabled (ESRCH)");

    // A limit of 0 with quota_bytes configured is B9's refusal (exit 75), and
    // the observation is not checked.
    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{0}, uint64_t{4096});
    };
    const QuotaObservation gone = ws::measure_quota(QuotaSettings{"required", 4096}, "/p/backend", 3000, reads);
    EXPECT_FALSE(gone.checked);
    EXPECT_TRUE(gone.refusal);
    EXPECT_EQ(gone.error,
              "space check: the user quota of uid 4242 on /p/backend reads no limit, but quota_bytes=4096 is "
              "configured (a tmpfs quota is lost at reboot): restart the unit, which re-applies it with setquota");

    // The same reading without quota_bytes is an unlimited quota with
    // accounting: checked, limit 0.
    const QuotaObservation unlimited = ws::measure_quota(QuotaSettings{"required", 0}, "/p/backend", 3000, reads);
    EXPECT_TRUE(unlimited.checked);
    EXPECT_TRUE(unlimited.error.empty());
    EXPECT_EQ(unlimited.limit, 0u);
    EXPECT_EQ(unlimited.used, 4096u);
    EXPECT_EQ(unlimited.available, 3000u) << "limit 0 means Go's Free is f_bavail";
}

// The two checked-quota cases headroom.available() (space.go:27-38) decides
// and that sampleSpace assigns to FsView.Free. Expected values are Go's own,
// printed by a probe of this repository's headroom.available and
// sampleSpace's step: a required quota on a store whose f_bavail is 3000.
// See go_headroom's comment for the formula.
TEST(Quota, CheckedQuotaFreeFollowsGoHeadroom) {
    QuotaReads reads = unused_reads();
    struct Reply {
        uint64_t limit;
        uint64_t used;
        uint64_t want;
    };
    // go-probe lines (go-probe.log): free=3000, 1536, 3000, 3000.
    const std::vector<Reply> replies = {
        // (a) limit-used (488000) > f_bavail (3000): Go Free = f_bavail.
        {1000000, 512000, 3000},
        // limit-used (1536) < f_bavail: Go Free = limit-used.
        {2048, 512, 1536},
        // (b) limit == 0, an accounting-only quota: Go Free = f_bavail.
        {0, 512, 3000},
        {0, 0, 3000},
    };
    for (const Reply &r : replies) {
        reads.user_quota = [r](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
            return std::make_pair(r.limit, r.used);
        };
        const QuotaObservation obs = ws::measure_quota(QuotaSettings{"required", 0}, "/p/backend", 3000, reads);
        ASSERT_TRUE(obs.checked) << "limit=" << r.limit << " used=" << r.used;
        ASSERT_TRUE(obs.error.empty());
        EXPECT_EQ(obs.available, r.want) << "limit=" << r.limit << " used=" << r.used;
    }

    // go_headroom itself, the same cases plus the unchecked and past-the-limit
    // ones (used > limit leaves 0, so Free is 0 whatever f_bavail is).
    EXPECT_EQ(ws::go_headroom(true, 3000, 1000000, 512000), 3000u);
    EXPECT_EQ(ws::go_headroom(true, 3000, 2048, 512), 1536u);
    EXPECT_EQ(ws::go_headroom(true, 3000, 0, 512), 3000u);
    EXPECT_EQ(ws::go_headroom(true, 3000, 100, 100), 0u);
    EXPECT_EQ(ws::go_headroom(true, 3000, 100, 101), 0u);
    EXPECT_EQ(ws::go_headroom(false, 3000, 2048, 512), 3000u);
}

// headroom.available's quota part saturates at 0 past the limit.
TEST(Quota, AvailableSaturates) {
    EXPECT_EQ(ws::quota_available(100, 40), 60u);
    EXPECT_EQ(ws::quota_available(100, 100), 0u);
    EXPECT_EQ(ws::quota_available(100, 101), 0u);
    EXPECT_EQ(ws::quota_available(0, 0), 0u);
}

// mountTarget: the mountpoint field (5) of the line whose id is statx's
// mount id, read from /proc/self/mountinfo.
std::string mount_target(const std::string &path) {
    struct statx stx {};
    EXPECT_EQ(::statx(AT_FDCWD, path.c_str(), 0, STATX_MNT_ID, &stx), 0) << path;
    std::ifstream in("/proc/self/mountinfo");
    std::string line;
    const std::string id = std::to_string(stx.stx_mnt_id);
    while (std::getline(in, line)) {
        std::istringstream f(line);
        std::vector<std::string> field;
        for (std::string w; f >> w;) {
            field.push_back(w);
        }
        if (field.size() > 4 && field[0] == id) {
            return field[4];
        }
    }
    ADD_FAILURE() << "mount id " << id << " not found for " << path;
    return {};
}

// quotaState over the injected reads, every sentence of durable.go. The
// sentences name the mount target, which is this host's mountpoint of the
// temporary directory's filesystem (a directory's statx mount id is its
// filesystem's root mount, so a test fixture path names "/").
TEST(Quota, QuotaStateSentences) {
    const ws::test::TempDir dir;
    ASSERT_TRUE(std::filesystem::create_directories(dir("store")));
    const std::string store = dir("store");
    const std::string target = mount_target(store);

    QuotaReads reads;
    reads.uid = [] { return 1000u; };
    reads.mount_has_quota = [](std::string_view) -> std::expected<bool, std::string> { return false; };
    EXPECT_EQ(ws::quota_state(store, reads), "not enforced, " + target + " has no usrquota");

    reads.mount_has_quota = [](std::string_view) -> std::expected<bool, std::string> { return true; };
    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::unexpected(std::string("quotactl_fd: quota not enabled (ESRCH)"));
    };
    EXPECT_EQ(ws::quota_state(store, reads),
              "unknown, the user quota on " + target + " cannot be read: quotactl_fd: quota not enabled (ESRCH)");

    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{0}, uint64_t{4096});
    };
    EXPECT_EQ(ws::quota_state(store, reads),
              "not enforced, no limit for uid 1000 on " + target +
                  " (the unit applies it with setquota at start)");

    // 96 GiB: strconv.FormatFloat(limit/(1<<30), 'f', -1, 64) prints "96".
    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{96} << 30, uint64_t{1} << 30);
    };
    EXPECT_EQ(ws::quota_state(store, reads), "96 GiB");
    // 2.5 GiB keeps its fraction.
    reads.user_quota = [](std::string_view) -> std::expected<std::pair<uint64_t, uint64_t>, std::string> {
        return std::make_pair(uint64_t{5} << 29, uint64_t{0});
    };
    EXPECT_EQ(ws::quota_state(store, reads), "2.5 GiB");

    // A root that cannot be statx'd names the statx failure and the root.
    const std::string missing = dir("no-such-store");
    EXPECT_EQ(ws::quota_state(missing, reads),
              "unknown, the mount of " + missing + " cannot be read: No such file or directory (os error 2)");
}

// On this host, through on_this_host's reads: the reply for this process's
// own uid on the temporary directory is a limit, or the read fails as Go's
// does; it is never a success with nothing in it (interpretQuota's two
// refusals are errors).
TEST(Quota, OnThisHostQuotaReadIsGoError) {
    const QuotaReads reads = QuotaReads::on_this_host();
    const ws::test::TempDir dir;
    const auto got = reads.user_quota(dir.path());
    if (!got) {
        const std::string why = got.error();
        EXPECT_TRUE(why.starts_with("quotactl_fd: ")) << why;
        EXPECT_TRUE(why == "quotactl_fd: quota not enabled (ESRCH)" ||
                    why == "quotactl_fd: reply lacks block limits or space (valid=0x0)" ||
                    why.starts_with("quotactl_fd: reply has no limits") || why.starts_with("open "))
            << why;
    } else {
        EXPECT_EQ(reads.uid(), ::getuid());
        EXPECT_TRUE(got->second > 0 || got->first > 0) << "a checked observation with nothing in it";
    }
}
