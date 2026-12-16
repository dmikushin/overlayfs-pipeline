// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Go daemon is the oracle for its own startup lifecycle. This test runs it
// and wscore_control on identical disposable configurations, receiving their
// NOTIFY_SOCKET datagrams on test-owned sockets and comparing their observable
// records to the Go-recorded golden.

#include "support.hpp"

#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_CPP_GOLDENS
#error "WS_CPP_GOLDENS must name the golden directory"
#endif
#ifndef WS_REPO
#error "WS_REPO must name repository root"
#endif

TEST(DaemonLifecycle, MatchesGoRecordPidNotifyAndStop) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string golden = std::string(WS_CPP_GOLDENS) + "/daemon_lifecycle_golden.json";
    const std::string verifier = std::string(WS_CPP_GOLDENS) + "/daemon_lifecycle_verify.py";
    ws::test::Exec probe("/usr/bin/python3", {verifier, "unused", WS_CONTROL, golden, dir("probe"), WS_REPO});
    EXPECT_EQ(probe.wait(), 0) << "the verifier names the Go or C++ lifecycle divergence";
}
