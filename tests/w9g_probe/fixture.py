#!/usr/bin/env python3
# The W9G fixture: the repo's own compact space-view fixture (names
# format_corpus_more_test.go's spaceViewRecord uses), laid out twice:
#
#   <dir>/data    the "host": proc/, sys/fs/cgroup/, etc/fuse.conf
#   <dir>/cgroup  the system cgroup tree: the daemon's own leaf
#
# Every name in the document is "/mnt/...": each run binds <dir>/data at /mnt
# in its own mount namespace, and the data dir's own name is only the script's
# handle on it. The probe runs each side on its own copy, so a write on one
# side (the publish) cannot reach the other's tree.
#
# Names (each is Go's, not invented here): folder f1 (cap 1 GiB) and f2 (cap
# 0) book; old.json lacks the "git" object and is skipped as loadFolder
# refuses it; torn.json does not parse and is skipped. The project alpha's
# file is <project_paths>/alpha, its path; src is inside the data dir.
#
# Prints {"root": ..., "data": ..., "cgroup": ..., "fixture": ...} as JSON.

import json, os, sys

ROOT = "/mnt"


def write(tree, rel, text):
    path = os.path.join(tree, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def folder_record(fid, project, cap):
    return json.dumps({
        "id": fid, "project": project, "owner_uid": 1000, "owner_gid": 1000,
        "generation": "alpha.3.git-" + "a" * 40, "lowers": [], "view": "", "views": 1,
        "mount": ROOT + "/f/" + fid, "parent": "", "path_in_container": "/w",
        "store": ROOT + "/store/" + fid, "max_upper_bytes": cap,
        "trash_max_bytes": 0, "created": "2026-12-16T00:00:00Z",
        "git": {"repo": "r", "base": "b"},
    }) + "\n"


def main():
    out = sys.argv[1]
    data = os.path.join(out, "data")
    cgroup = os.path.join(out, "cgroup")
    # Each project's file path is its directory's name, so both sides' engine
    # paths carry one spelling of each directory.
    named = ROOT
    store = named + "/store"
    for d in ("store", "state/folders", "view", "projects", "f", "src/alpha", "s"):
        os.makedirs(os.path.join(data, d), exist_ok=True)
    os.makedirs(cgroup)

    # /proc
    write(data, "proc/meminfo",
          "MemTotal:       131072000 kB\nMemFree:         1000000 kB\nMemAvailable:    26214400 kB\n"
          "SwapTotal:       8388608 kB\nSwapFree:        7340032 kB\n")
    write(data, "proc/pressure/memory",
          "some avg10=1.25 avg60=0.50 avg300=0.10 total=123\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0\n")
    write(data, "proc/pressure/cpu",
          "some avg10=0.75 avg60=0.25 avg300=0.05 total=99\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0\n")
    write(data, "proc/self/mountinfo",
          "25 30 0:24 / /sys rw,nosuid - sysfs sysfs rw\n"
          "30 25 0:25 / /proc rw - proc proc rw\n"
          "40 25 0:40 / /home/marcusmae/f/mnt1 rw - fuse.sshfs sshfs rw\n"
          "41 25 0:41 / /home/marcusmae/f/mnt2 rw - fuse.custom x rw\n")
    write(data, "proc/self/cgroup", "0::/user.slice/user@1000.service/w9g.scope/daemon\n")
    write(data, "proc/self/oom_score_adj", "0\n")
    # /proc/self/fd remains the test process's own directory.

    # the host's /sys/fs/cgroup total: the units, one service, its leaf,
    # a scope that is not a leaf (no memory controller). The daemon's own
    # leaf is the one in <dir>/cgroup.
    write(data, "sys/fs/cgroup/user.slice/cgroup.controllers", "cgroup\n")
    write(data, "sys/fs/cgroup/user.slice/user@1000.service/cgroup.controllers",
          "cpuset cpu io memory pids\n")
    write(data, "sys/fs/cgroup/user.slice/user@1000.service/cgroup.subtree_control", "+memory +pids\n")
    write(data, "sys/fs/cgroup/user.slice/user@1000.service/svc.scope/cgroup.controllers", "cgroup\n")
    write(data, "sys/fs/cgroup/user.slice/user@1000.service/w9g.scope/cgroup.controllers", "cgroup\n")
    write(data, "sys/fs/cgroup/user.slice/user@1000.service/w9g.scope/cgroup.procs", "100 101 102 103\n")

    write(data, "etc/fuse.conf", "# mount_max = 100\nmount_max = 300\n")

    # the system cgroup tree: the daemon's leaf, capped by 64 GiB.
    leaf = cgroup + "/user.slice/user@1000.service/w9g.scope/daemon"
    write(cgroup, "user.slice/user@1000.service/w9g.scope/cgroup.controllers", "cgroup\n")
    write(cgroup, "user.slice/user@1000.service/w9g.scope/daemon/memory.max", "68719476736\n")
    write(cgroup, "user.slice/user@1000.service/w9g.scope/daemon/memory.current", "12345\n")
    # The probe process's own leash, as setupJobCgroups sees a daemon already
    # moved: the script rewrites it with the pid that runs each side.
    write(cgroup, "user.slice/user@1000.service/w9g.scope/daemon/cgroup.procs", str(os.getpid()) + "\n")
    os.makedirs(leaf, exist_ok=True)

    # the store's tree
    # The project's path is the mount-point spelling, as in a fixture whose
    # paths keep their /etc name when the tree is written; the other side
    # reads the same spellings through its mount.
    # The folder records still name alpha, but no stored project is needed for
    # this loop iteration. This avoids a project-path policy test hiding the
    # sampler/ledger comparison.
    write(data, "state/folders/f1.json", folder_record("f1", "alpha", 1 << 30))
    write(data, "state/folders/f2.json", folder_record("f2", "alpha", 0))
    write(data, "state/folders/old.json", json.dumps({
        "id": "old", "project": "alpha", "kind": "git", "max_upper_bytes": 4096}) + "\n")
    write(data, "state/folders/torn.json", "{not json\n")
    write(data, "src/alpha/README", "alpha\n")
    cfg = {
        "root": store, "socket": named + "/s/plugin.sock", "control": named + "/s/control.sock",
        "state": named + "/state", "view": named + "/view", "projects": named + "/projects",
        "log_file": named + "/audit.jsonl", "user_quota": "off", "min_free_bytes": 0,
        "max_backend_bytes": 0, "project_paths": [ROOT + "/src"], "log_max_bytes": 16777216,
        "log_keep": 4, "checkpoint_depth": 2, "maintenance_every": 1,
        "maintenance_min_interval_seconds": 3600, "lock_timeout_seconds": 5,
        "publication_wait_seconds": 5, "max_clients": 8, "sweep_timeout_seconds": 5,
        "reap_interval_seconds": 3600, "request_timeout_seconds": 5, "cleanup_timeout_seconds": 1,
    }
    write(data, "config.json", json.dumps(cfg) + "\n")
    print(json.dumps({"root": out, "data": data, "cgroup": cgroup, "fixture": data}))


if __name__ == "__main__":
    main()
