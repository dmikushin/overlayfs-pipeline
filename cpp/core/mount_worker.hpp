// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <signal.h>

#include <string>
#include <vector>

#include "core/snapstore.hpp"

namespace ws {

// Go main.go execute/mounted: run ARGV in a new user, mount and PID namespace
// after mounting SNAPSHOT at TARGET. The parent returns the command's status.
int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                     const std::vector<std::string> &argv, std::string isolation_json, int lease_fd,
                     volatile sig_atomic_t *child_pid);

inline int run_mount_worker(const std::string &target, const std::vector<SnapMount> &snapshot,
                            const std::vector<std::string> &argv, int lease_fd = -1,
                            volatile sig_atomic_t *child_pid = nullptr) {
    return run_mount_worker(target, snapshot, argv, "null", lease_fd, child_pid);
}

/// `mount-worker PATH MOUNTS ISOLATE COMMAND [ARGS...]`, Go mounted's internal
/// command surface. ISOLATE is decoded only as JSON null: archive and restore
/// pass nil, as archiveSnapshot and restoreSnapshot do.
int mount_worker_main(int argc, char **argv);

/// `mount-worker-wait CHILD GATE-FD`, Go mountWorkerWait's internal surface:
/// pid 1 of the build's PID namespace writes the gate byte, reaps the build
/// and exits with its status.
int mount_worker_wait(int argc, char **argv);

/// `fork-mount-helper TARGET OPTIONS`, Go forkMountHelper's internal surface:
/// execs the fork bound at /.overlayfs-pipeline/fuse-overlayfs.
int fork_mount_helper(int argc, char **argv);

} // namespace ws
