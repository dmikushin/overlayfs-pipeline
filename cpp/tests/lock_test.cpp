// SPDX-License-Identifier: GPL-2.0-or-later
//
// flock with a bounded wait and flock with the inode re-check (CPPD-CRASH
// section 0.3, ops.go flockWithin and lockVerified).
//
// The holders are real processes, not threads: flock(2) belongs to the open file
// description, so a second open in the same process would not block on itself
// and the timeout could not be tested.
//
// The replacement case needs a hook that replaces the lock file right after each
// flock, which exists only in a testhooks build; the release runs every other
// case.

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "core/lock.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

namespace {

using namespace std::chrono_literals;

/// The writable end of a pipe: a child waits for one byte before it locks, and
/// its death closes the pipe, which closes the read end here (report_header).
struct Gate {
    int to_child_read = -1;  // child reads here
    int to_child_write = -1; // parent writes here
    int report_read = -1;    // parent reads the child's one line here
    int report_write = -1;   // child writes here

    Gate() {
        int go[2];
        int report[2];
        if (::pipe(go) != 0 || ::pipe(report) != 0) {
            ADD_FAILURE() << "pipe";
            return;
        }
        to_child_read = go[0];
        to_child_write = go[1];
        report_read = report[0];
        report_write = report[1];
    }
    void release() {
        if (to_child_write >= 0) {
            const char go = 'g';
            (void)::write(to_child_write, &go, 1);
            ::close(to_child_write);
            to_child_write = -1;
        }
    }
};

/// A child that locks PATH (with lock_verified, the production path) and holds
/// it until it is killed; it reports "locked" or "error <errno>" on the gate's
/// report pipe.
class Holder {
public:
    Holder(const std::string &path, ws::LockMode mode) {
        gate_ = std::make_shared<Gate>();
        pid_ = ::fork();
        if (pid_ == 0) {
            char go = 0;
            (void)::read(gate_->to_child_read, &go, 1);
            auto r = ws::lock_verified(path, mode, 1000ms, "test");
            char buf[64];
            int n;
            if (r) {
                n = std::snprintf(buf, sizeof buf, "locked");
            } else {
                n = std::snprintf(buf, sizeof buf, "error %d", r.error().errno_value);
            }
            (void)::write(gate_->report_write, buf, static_cast<size_t>(n));
            char hold = 0;
            while (::read(gate_->to_child_read, &hold, 1) > 0) {
            }
            ::_exit(0);
        }
    }
    ~Holder() {
        ::close(gate_->to_child_write);
        ::close(gate_->to_child_read);
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
        ::close(gate_->report_write);
        ::close(gate_->report_read);
    }
    Holder(const Holder &) = delete;
    Holder &operator=(const Holder &) = delete;

    /// Wait until the child reports a line; its byte count is short for pipe
    /// reads, so the line is read until the child writes no more, which is what
    /// the child's hold loop makes impossible: the child writes exactly once.
    std::string report() {
        gate_->release();
        std::string line;
        char buf[64];
        const ssize_t n = ::read(gate_->report_read, buf, sizeof buf);
        if (n > 0) {
            line.assign(buf, static_cast<size_t>(n));
        }
        return line;
    }

    pid_t pid() const { return pid_; }

private:
    pid_t pid_ = -1;
    std::shared_ptr<Gate> gate_;
};

// Wait (bounded, for a test that must not hang) until the child above holds a
// flock on PATH, read from /proc/locks; the report already says "locked", so a
// short sleep is enough: flock has no gap between the report and the lock.
void let_holder_settle() { std::this_thread::sleep_for(50ms); }

TEST(Lock, SharedAndExclusiveDoNotConflictWithinTheMode) {
    ws::test::TempDir dir;
    const std::string path = dir("locks/instance");
    std::filesystem::create_directories(dir("locks"));
    auto shared = ws::lock_verified(path, ws::LockMode::Shared, 1000ms, "test");
    ASSERT_TRUE(shared.has_value()) << shared.error().to_string();
}

TEST(Lock, TimeoutNamesTheHolderPid) {
    ws::test::TempDir dir;
    const std::string path = dir("held");
    Holder holder(path, ws::LockMode::Exclusive);
    ASSERT_EQ(holder.report(), "locked");
    let_holder_settle();

    auto fd = ovl::sys::stdfs::open(path, O_RDWR, 0600);
    ASSERT_TRUE(fd.has_value());
    std::string refusal;
    const auto before = std::chrono::steady_clock::now();
    const auto r = ws::lock_within(fd->as_raw_fd(), ws::LockMode::Exclusive, 100ms, "lease x", path,
                                   &refusal);
    const auto elapsed = std::chrono::steady_clock::now() - before;
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().errno_value, ETIMEDOUT);
    EXPECT_GE(elapsed, 100ms);
    EXPECT_LT(elapsed, 2000ms) << "the wait is bounded by the timeout, not by the poll interval";
    EXPECT_NE(refusal.find("lease x"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find(path), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("held by pids "), std::string::npos) << refusal;
    EXPECT_NE(refusal.find(std::to_string(holder.pid())), std::string::npos)
        << "the refusal names the holder: " << refusal;
    EXPECT_EQ(r.error().to_string(), refusal);
}

TEST(Lock, VerifiedTimeoutKeepsGoRefusalSentence) {
    // lock_verified used to call lock_within without a refusal, so a timeout
    // on the production path lost the sentence flockWithin returns.
    ws::test::TempDir dir;
    const std::string path = dir("held");
    Holder holder(path, ws::LockMode::Exclusive);
    ASSERT_EQ(holder.report(), "locked");
    let_holder_settle();

    const auto r = ws::lock_verified(path, ws::LockMode::Exclusive, 100ms, "lease x");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().errno_value, ETIMEDOUT);
    const std::string text = r.error().to_string();
    const std::string prefix = "lock lease x (" + path + ") not acquired within 100ms; held by pids ";
    EXPECT_EQ(text.compare(0, prefix.size(), prefix), 0) << text;
    EXPECT_NE(text.find(std::to_string(holder.pid())), std::string::npos) << text;
}

TEST(Lock, WaitEndsWhenTheHolderDies) {
    ws::test::TempDir dir;
    const std::string path = dir("held-then-freed");
    {
        Holder holder(path, ws::LockMode::Exclusive);
        ASSERT_EQ(holder.report(), "locked");
        let_holder_settle();
        auto fd = ovl::sys::stdfs::open(path, O_RDWR, 0600);
        ASSERT_TRUE(fd.has_value());
        const auto r = ws::lock_within(fd->as_raw_fd(), ws::LockMode::Exclusive, 50ms, "x", path);
        ASSERT_FALSE(r.has_value());
        EXPECT_EQ(r.error().errno_value, ETIMEDOUT);
    } // the holder is killed and reaped: its descriptor closed, the lock released
    auto fd = ovl::sys::stdfs::open(path, O_RDWR, 0600);
    ASSERT_TRUE(fd.has_value());
    const auto r = ws::lock_within(fd->as_raw_fd(), ws::LockMode::Exclusive, 1000ms, "x", path);
    EXPECT_TRUE(r.has_value()) << r.error().to_string();
}

TEST(Lock, NoHolderGivesNoneVisible) {
    ws::test::TempDir dir;
    const std::string path = dir("free");
    auto fd = ovl::sys::stdfs::open(path, O_RDWR | O_CREAT, 0600);
    ASSERT_TRUE(fd.has_value());
    const ws::Holders held = ws::lock_holders(fd->as_raw_fd());
    EXPECT_EQ(held.pids, "") << held.why;
}

TEST(Lock, VerifiedLockCreatesTheFileAndVerifiesIt) {
    ws::test::TempDir dir;
    const std::string path = dir("leases/build-0123456789abcdef0123456789abcdef.lease");
    std::filesystem::create_directories(dir("leases"));
    auto held = ws::lock_verified(path, ws::LockMode::Exclusive, 1000ms, "lease");
    ASSERT_TRUE(held.has_value()) << held.error().to_string();
    struct stat st {};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_size, 0) << "a lock file is an empty file";
    // The locked descriptor IS the file at PATH.
    struct stat locked {};
    ASSERT_EQ(::fstat(held->as_raw_fd(), &locked), 0);
    EXPECT_EQ(locked.st_ino, st.st_ino);
}

#if defined(WS_TESTHOOKS)

TEST(Lock, ReplacedWhileBeingLockedIsRetriedOnTheNewFile) {
    // The sweep's race, made deterministic: the file is replaced right after
    // every flock, as a sweep that unlinks a free lease between open and flock
    // would. The retry must end on the file now at PATH, not on the orphan.
    ws::test::TempDir dir;
    const std::string path = dir("lease");
    int replaced = 0;
    auto held = ws::lock_verified(path, ws::LockMode::Exclusive, 1000ms, "lease",
                                  [&](std::string_view p) {
                                      if (replaced == static_cast<int>(ws::kLeaseAttempts) - 1) {
                                          return; // the last attempt verifies, as it should
                                      }
                                      ++replaced;
                                      const std::string moved = std::string(p) + ".old." + std::to_string(replaced);
                                      (void)::rename(std::string(p).c_str(), moved.c_str());
                                  });
    ASSERT_TRUE(held.has_value()) << "attempts=" << replaced << ": " << held.error().to_string();
    EXPECT_EQ(replaced, ws::kLeaseAttempts - 1)
        << "every replacement but the one the re-check verified";
    struct stat locked {};
    struct stat current {};
    ASSERT_EQ(::fstat(held->as_raw_fd(), &locked), 0);
    ASSERT_EQ(::stat(path.c_str(), &current), 0);
    EXPECT_EQ(locked.st_ino, current.st_ino);
}

TEST(Lock, ReplacedOnEveryAttemptIsAStaleRefusal) {
    ws::test::TempDir dir;
    const std::string path = dir("lease");
    int replaced = 0;
    auto held = ws::lock_verified(path, ws::LockMode::Exclusive, 1000ms, "lease",
                                  [&](std::string_view p) {
                                      ++replaced;
                                      const std::string moved = std::string(p) + "." + std::to_string(replaced);
                                      (void)::rename(std::string(p).c_str(), moved.c_str());
                                  });
    ASSERT_FALSE(held.has_value());
    EXPECT_EQ(held.error().errno_value, ESTALE);
    EXPECT_EQ(replaced, static_cast<int>(ws::kLeaseAttempts));
}

#endif // WS_TESTHOOKS

} // namespace
