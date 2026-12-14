// SPDX-License-Identifier: GPL-2.0-or-later
//
// The test binary's main: helper modes a test can exec the binary into, and
// otherwise gtest's runner. exec starts the helper with the envp the test
// passes, which is also how the daemon runs a request (one child per request).
//
//   <binary> --die POINT                 hit POINT; exit 3 when it returns
//   <binary> --write-kill PATH BYTES POINT
//                                        atomic_write(PATH, BYTES) with
//                                        BUILD_SNAPSHOTTER_TEST_KILL_AT=POINT
//                                        set in this process; exit 0 or 1
//   <binary> --admission-count STATE COUNT EVERY WAIT_MS
//                                        COUNT countAdmission calls, no output
//   <binary> --publish-cas STATE EXPECTED NEXT
//                                        one publishHead; exit 0 or 2 (stale)
//   <binary> --deliver op ADDRESS CHILD RECORD
//                                        record CHILD on RECORD (leave|reap)
//   <binary> --gtest_filter=...          gtest

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "core/folder_restore_state.hpp"
#include "core/gc_sweep.hpp"
#include "core/killpoint.hpp"
#include "core/journal.hpp"
#include "core/killpoint.hpp"
#include "core/publication.hpp"
#include "core/store_loss.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

namespace {

int helper_main(int argc, char **argv) {
    if (argc < 2) {
        return -1;
    }
    const std::string mode = argv[1];
    if (mode == "--die" && argc == 3) {
        ws::testhook::die(argv[2]);
        return 3;
    }
    if (mode == "--write-kill" && argc == 5) {
        setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", argv[4], 1);
        const auto r = ws::atomic_write(argv[2], argv[3]);
        return r ? 0 : 1;
    }
    // Journal write through write_purge_journal, so the kill is inside the
    // journal writer's atomic_write, not a bare write. argv: STATE NEWPATH POINT.
    if (mode == "--purge-kill" && argc == 5) {
        setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", argv[4], 1);
        ws::Layout layout;
        layout.state = argv[2];
        const auto r = ws::write_purge_journal(layout, "demo", {argv[3]});
        return r ? 0 : 1;
    }
    // --rotate PATH MAX KEEP MODE RECORD: open_rotating_path then append RECORD.
    // A process whose BUILD_SNAPSHOTTER_TEST_KILL_AT is log-rotating dies inside
    // the rotation, after the gap shift and before the live file is renamed.
    if (mode == "--rotate" && argc == 7) {
        const int64_t max_bytes = std::stoll(argv[3]);
        const int keep = std::stoi(argv[4]);
        const auto file_mode = static_cast<uint32_t>(std::stoul(argv[5], nullptr, 8));
        auto fd = ws::open_rotating_path(argv[2], max_bytes, keep, file_mode, std::chrono::seconds(5));
        if (!fd) {
            return 1;
        }
        auto wrote = ovl::sys::stdfs::write_all(fd->as_raw_fd(), argv[6]);
        return wrote ? 0 : 1;
    }
    // --restore-refuse STORE LINE: a restore job that refuses before its plan.
    // It prints its refusal line on stderr and exits 3; STORE is the folder's
    // store it did not create.
    if (mode == "--restore-refuse" && argc == 4) {
        std::fprintf(stderr, "%s\n", argv[3]);
        return ws::kRestoreRefusalExit;
    }
    // --store-loss OP ROOT STATE: recover / reset-boot / write-id. The kill
    // variable is the child's environment, not an argument: STORE_KILL_AT for
    // the store points, KILL_AT for storeid-pending and storeid-store.
    if (mode == "--store-loss" && argc == 5) {
        ws::Layout layout;
        layout.root = argv[3];
        layout.state = argv[4];
        const std::string op = argv[2];
        std::expected<void, ws::IoError> r;
        if (op == "recover") {
            r = ws::recover_store(layout);
        } else if (op == "reset-boot") {
            r = ws::reset_boot(layout);
        } else if (op == "write-id") {
            r = ws::write_store_id(layout);
        } else {
            std::fprintf(stderr, "helper: unknown store-loss op %s\n", op.c_str());
            return 2;
        }
        if (!r) {
            std::fprintf(stderr, "store-loss %s: %s\n", op.c_str(), r.error().to_string().c_str());
            return 1;
        }
        return 0;
    }
    // --admission-count STATE COUNT EVERY WAIT_MS: COUNT admissions against one
    // state directory in this process, the child of the concurrency test.
    if (mode == "--admission-count" && argc == 6) {
        const int count = std::stoi(argv[3]);
        const int every = std::stoi(argv[4]);
        const auto wait = std::chrono::milliseconds(std::stoll(argv[5]));
        for (int i = 0; i < count; ++i) {
            if (!ws::count_admission(argv[2], every, wait)) {
                return 1;
            }
        }
        return 0;
    }
    // --deliver op ADDRESS CHILD RECORD: one recorded PID, put through what an
    // exit path does to the binary running it, as Handover.NoProcessLeftFromAnEarlierRun
    // asks. "leave" records CHILD on RECORD and returns at once, as a killed
    // test binary leaves it (nothing here stops it: the test that finds it
    // reaps it, as init reaps an orphan); "reap" additionally reaps it, CHILD
    // being this process's own child. ADDRESS is the test that started this
    // process: CHILD is only touched when its parent is this one.
    if (mode == "--deliver" && argc == 6) {
        const pid_t address = static_cast<pid_t>(std::stol(argv[2]));
        const pid_t child = static_cast<pid_t>(std::stol(argv[3]));
        const std::string op = argv[4];
        if (child <= 0 || ws::test::proc_stat_field(child, 4) != address) {
            std::fprintf(stderr, "helper: --deliver: pid %d is not a child of %d\n", static_cast<int>(child),
                         static_cast<int>(address));
            return 2;
        }
        ws::test::TestStarted recorder;
        recorder.add(child, argv[5]);
        if (op == "reap") {
            int status = 0;
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
            }
            return 0;
        }
        if (op == "leave") {
            return 0;
        }
        std::fprintf(stderr, "helper: --deliver op %s is not leave or reap\n", op.c_str());
        return 2;
    }
    // --publish-cas STATE EXPECTED NEXT: one publishHead compare-and-swap.
    // Exit 0 published, 2 the stale refusal (Go's sentence on stderr), 1 any
    // other failure.
    if (mode == "--publish-cas" && argc == 5) {
        auto r = ws::publish_head(argv[2], argv[3], argv[4]);
        if (r) {
            return 0;
        }
        std::fprintf(stderr, "%s\n", r.error().text.c_str());
        return !r.error().text.empty() && r.error().text.starts_with(ws::kStaleHead) ? 2 : 1;
    }
    // --sweep STATE ROOT PROJECTS LOCK_TIMEOUT_MS TIMEOUT_S EVERYTHING ROOT...
    // one gc_sweep -apply in this process (the operator's `sweep -apply`); the
    // kill variable is this process's environment. A timeout stop is exit 75
    // with its refusal on stderr, a refusal 1, a removal failure 1.
    if (mode == "--sweep" && argc >= 8) {
        ws::GcSweepConfig cfg;
        cfg.state = argv[2];
        cfg.root = argv[3];
        cfg.projects = argv[4];
        const auto lock_timeout = std::chrono::milliseconds(std::stoll(argv[5]));
        const int timeout_s = std::stoi(argv[6]);
        const bool everything = std::string(argv[7]) == "everything";
        std::vector<std::string> roots(argv + 8, argv + argc);
        const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(timeout_s);
        auto swept = ws::gc_sweep(cfg, roots, true, everything, stop_at, timeout_s, lock_timeout);
        if (!swept) {
            std::fprintf(stderr, "%s\n", swept.error().to_string().c_str());
            return ws::gc_sweep_timeout_seconds(swept.error().text) ? 75 : 1;
        }
        return 0;
    }
    if (mode.rfind("--gtest", 0) == 0 || mode.rfind("-", 0) != 0) {
        return -1; // not a helper mode: gtest's own arguments
    }
    std::fprintf(stderr, "helper: unknown mode %s\n", mode.c_str());
    return 2;
}

} // namespace

int main(int argc, char **argv) {
    const int helper = helper_main(argc, argv);
    if (helper >= 0) {
        return helper;
    }
    // Every child a test forks dies with this process (PR_SET_PDEATHSIG is
    // inherited across fork and exec), so a test server cannot outlive a test
    // binary killed by an aborted assertion or a timeout. The signal belongs
    // to the thread that sets it, so it is set here, on the main thread, which
    // outlives RUN_ALL_TESTS; a test that forks from a thread of its own loses
    // it.
    ws::test::set_parent_death_signal(ws::test::kChildDeathSignal);
    // One order holds, and it is this run's own: the last Handover test reads
    // WS_STARTED_RECORD and stops what no destructor could — a process of a
    // binary ctest killed. A test does not take anyone else's record.
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
