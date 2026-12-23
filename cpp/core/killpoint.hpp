// SPDX-License-Identifier: GPL-2.0-or-later
//
// Kill points: one named point per process environment, a once-claim directory
// and a SIGKILL (port of internal/engine/journal.go:22-45, CPPD-CRASH section
// 1.1).
//
// A kill point is a line a test build dies at when the environment names it.
// The Go engine has one point per process (BUILD_SNAPSHOTTER_TEST_KILL_AT) and
// runs one process per request, so the point kills that request only (R8 keeps
// the process-per-request model for the port). WS_KILL_POINT(name) is that hook
// on the C++ side; in the release library it is a no-op with no branch and no
// variable name in the binary (core/hooks_release.cpp).
//
// Who reads the environment, and when: core/hooks_testhooks.cpp reads
// BUILD_SNAPSHOTTER_TEST_KILL_AT once (magic static, cached at the first call)
// and the once-claim directory BUILD_SNAPSHOTTER_TEST_KILL_ONCE with it.
// BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT belongs to the store-loss driver
// (integration_test.py killed_daemon), which passes the point through that
// variable; the port's store code reads it with ws::store_kill_at() when store
// points are ported. Until then a point named only in STORE_KILL_AT does not
// fire, the same as in Go, where killPoint() reads KILL_AT only.
//
// BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS is not a point: publish_delay() reads
// it on each call and sleeps, widening publishHead's read-compare-write window
// so that ConcurrentPublishKeepsOneWinner fails when the flock is removed. It
// has no Go counterpart (the Go test observes the race without it).

#pragma once

#include <string>
#include <functional>
#include <string_view>

namespace ws {

/// Whether this build carries kill hooks. False in the release library.
constexpr bool testhooks_built() noexcept {
#ifdef WS_TESTHOOKS
    return true;
#else
    return false;
#endif
}

namespace testhook {

/// The point this process dies at (BUILD_SNAPSHOTTER_TEST_KILL_AT), read once.
/// The release returns "" without reading the environment.
std::string_view configured_kill_at();

/// The point BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT names, read once. The store
/// driver's channel to the store-loss kill points; not consulted by
/// WS_KILL_POINT.
std::string_view configured_store_kill_at();

/// BUILD_SNAPSHOTTER_TEST_BOOT_ID when this build honours it, otherwise "".
/// The release returns "" and does not compile the variable name.
std::string configured_boot_id();

/// Claim POINT for this process: create <BUILD_SNAPSHOTTER_TEST_KILL_ONCE>/<point
/// with '/' -> '_'>.killed with O_CREAT|O_EXCL. Returns whether the point may
/// fire: always true when KILL_ONCE is unset, and true only for the process
/// that created the marker when it is set (the Go r4_once contract: the request
/// that later checks the recovery is not killed in turn). The Go code relies on
/// O_EXCL alone; so does this.
bool claim_once(std::string_view point);

/// Die at POINT when this process is configured for it and, under KILL_ONCE,
/// this process claimed it: SIGKILL to self; if the process is a PID namespace
/// init that ignores it (the fork-mount worker), _exit(137), which the kernel
/// turns into the end of the whole namespace. Returns without effect otherwise,
/// in both builds, so a call site never has to know which build it is in.
void die(std::string_view point) noexcept;

/// storeKillPoint (storeloss.go): STORE_KILL_AT, no once-claim. SIGKILL to
/// self, then _exit(137) if the signal was ignored. The release is empty.
/// Not WS_KILL_POINT: that macro reads KILL_AT only, and a point named only
/// in STORE_KILL_AT must not fire there.
void die_store(std::string_view point) noexcept;

/// Go's testHook(name): the value of BUILD_SNAPSHOTTER_TEST_<NAME> in the
/// testhooks build, "" in the release (no variable name is compiled in).
std::string test_hook(std::string_view name);

/// Go's testHookPrefix: "BUILD_SNAPSHOTTER_TEST_" in the testhooks build, ""
/// in the release. A caller forwards a hook to a job unit as -E PREFIX+name.
std::string test_hook_prefix();

/// BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS: how long publish_head holds its
/// lock after reading the head and before writing it, widening the
/// read-compare-write window so a test can observe the flock. Read once per
/// call; unset, empty or not a positive decimal is no delay, and the release
/// is always no delay.
void publish_delay();

/// The two serve-only Go test hooks. Their implementations are selected with
/// the existing hook source, so a release contains neither hook name.
bool snapserve_silent();
/// Delays after the caller holds boot.lock exclusively. Returns false when STOP
/// becomes true while waiting, matching serveOn's ctx.Done branch.
bool snapserve_open_delay(std::string_view config_path, const std::function<bool()> &stop);

/// jobGate (hooks_test_build.go): a folder job of operation OP waits for a
/// shared flock on PATH while <dir of CONFIG_PATH>/test-hooks/JOB_GATE holds
/// "PATH OP" and the harness holds the lock. While test-hooks/JOB_STUBBORN
/// holds OP, the gated job first starts a child that ignores SIGTERM and
/// writes its pid to test-hooks/JOB_STUBBORN.pid. The release does nothing.
void job_gate(std::string_view config_path, std::string_view op);

/// jobTrace: the constructor appends "start PID MONO_NS ID OP" to the file
/// <dir of CONFIG_PATH>/test-hooks/JOB_TRACE names, the destructor the "end"
/// line. The release does nothing.
class JobTrace {
public:
    JobTrace(std::string_view config_path, std::string_view id, std::string_view op);
    ~JobTrace();
    JobTrace(const JobTrace &) = delete;
    JobTrace &operator=(const JobTrace &) = delete;

private:
    std::string path_;
    std::string what_;
};

} // namespace testhook
} // namespace ws

/// WS_KILL_POINT("name") -- the point name is a literal so that the source
/// scanner (journal-points, CPPD-CRASH section 1.2) can find it.
#define WS_KILL_POINT(point) ::ws::testhook::die(point)
