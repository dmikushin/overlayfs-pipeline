---
name: overlayfs-pipeline
description: Develop and operate the overlayfs-pipeline workspace service: two programs (workspaced, workspace), git bases with private per-container layers, named caches, agent folders and their leases, snapshot maintenance, releases and store loss.
---

# OverlayFS pipeline

Two programs, one build. `workspaced` is the daemon and the service's own commands, run as the service user;
`workspace` is the user program: it starts containers as the caller and sends the operator's queries to the
daemon's control socket. A *base* is a read-only versioned tree the service checks out of a Git repository
(kind `git`); a container attaches bases and caches as named targets, each git attachment a private writable
layer of its own. A `cache` is a Unix socket of a cache service the operator runs. Git owns commits, hooks,
remotes and publication; the service neither runs project builds nor judges commits, and nothing in it is
specific to one project.


`README.md` at the repository root is the overview; this document is the operational reference. Read the
commit history of the code you change (`git log -S`) before changing lifecycle or storage behaviour, and
record evidence against the exact revision.

## Build and test

```sh
GO111MODULE=on go build -tags testhooks -o OUT/ ./cmd/workspaced ./cmd/workspace   # OUT outside the checkout; test build for integration_test.py
GO111MODULE=on go build -o OUT/ ./cmd/workspaced ./cmd/workspace                  # release builds (no hooks)
GO111MODULE=on go test -count=1 ./cmd/... ./internal/...                          # unit tests (internal/engine); the packages under tests/ are recorders, run by their own scripts
python3 integration_test.py OUT/workspaced                                        # every scenario; the ones that mount or suspend a filesystem need passwordless sudo
python3 integration_test.py OUT/workspaced -k NAME                                # one scenario
python3 integration_test.py OUT/workspaced -k engine_has_no_project_identifiers   # deny-list over engine sources and documents
deploy/selftest-isolation.sh --negative             # real disposable system user (sudo): kernel-permission proof and its negative controls
deploy/negative-controls.py MUTDIR [NAME...]        # one mutant per protection; its scenario must fail
```

`tests/scratch_paths.py` prints the host paths the suites use (`$OVERLAYFS_PIPELINE_SCRATCH`, else
`CHECKOUT/.scratch`). The folder scenarios need the fuse-overlayfs fork (`deploy/build-fuse-overlayfs.sh
SCRATCH/fuse-build`; `tests/fuse_overlayfs_regress.py` must pass 24/24) and the legacy fixture
`tests/legacy_wt.py`. A full run of `integration_test.py` also needs: the fork at `OUT/bin/fuse-overlayfs`
(`compose_path_only` runs the binary of OUT itself); `user_allow_other` in `/etc/fuse.conf` (folder mounts use
`allow_other`; without it the folder's unit exits 1); `FOLDER_FUSE` (the fork binary) and `FOLDER_BWRAP` (a directory
with `_bwrap.so` and `libbwrap.so.0` from `third_party/bubblewrap`); the system users `overlayfs-pipeline-exp`
(lingering) and `overlayfs-pipeline-exp-agent` (a member of the first one's group). Every safety mechanism needs a negative control: remove the mechanism and show the
matching scenario fails.

## The two programs

`workspaced` runs as the service user (`cmd/workspaced`): `daemon`, `init`, `serve` (the plugin without the
control socket), `sweep -apply`, `remove`, `archive`, `restore`, `pin`, `pause`, `resume`, `generation`,
`check-state`, `check-quota-mount`, `handover`, `journal-points`, and the hidden helpers it re-executes itself
(`mount-worker`, `mount-worker-wait`, `fork-mount-helper`, `build-exec-gate`, `request-supervisor`, `fs-read`,
`audit-append`, `folder-mount`, `folder-job`, `restore-runtime`).

`workspace` runs as the caller (`cmd/workspace`; it refuses root and setuid): `up`, `down`, `rm`, `logs`, `ps`,
`git create|ls|rm`, `cache create|rm`, `agent`, and the queries it sends through the control socket (`status`,
`explain`, `service-logs`, `config`, `list`, `head`, `folder`, the `sweep` plan), plus the hidden
`run-container` its container units run.

The control socket: `$BUILD_SNAPSHOTTER_CONTROL` (default `/run/overlayfs-pipeline/control.sock`, 0660). A
request is one line `{"argv": [...]}` (at most 64 KiB and 5 descriptors, within `request_timeout_seconds`;
replies within the same deadline) with stdin, stdout, stderr and any pack descriptors passed by SCM_RIGHTS.
Every request is a typed operation checked field by field (`requestSchemas`: allowed flags with value
patterns, required flags, descriptor counts, positionals); the rest is refused with exit 2. `sweep -apply`
and `-everything`, `remove`, `archive`, `restore`, `pin`, `pause`, `resume`, `generation` and `down -purge`
are operator-only: run them as the service user with `-config`.

Exit status: 0 ok, 1 failure, 2 usage or configuration, 75 refused for now (paused, low space, lock timeout);
a failing command keeps its own status. Every process logs to stderr (text) and, with `log_file`, to a
size-rotated JSON audit log whose records carry `component`, `op`, `request` (one id per client request,
shared by all its processes), `invocation`, `pid`, and the base or snapshot where relevant.

**No operator authentication, by design.** Owner and agents run under one uid, so no check the engine could
make (group membership, process ancestry, a second credential, out-of-band confirmation) separates them:
every candidate is bypassable by the same uid. The engine's job is to make mistakes harmless, not to tell who
made them: `up` is idempotent, `down` deletes nothing, destructive actions are bounded, and every request is
audited with pid, uid and cmdline.

## Configuration

The config file is the operator's: `workspaced init` writes it (`deploy/provision.sh` runs it) and
`workspaced daemon -config FILE` reads it. Every command reads the JSON named by `-config` or
`$BUILD_SNAPSHOTTER_CONFIG`; unknown keys and invalid values are errors. `init` never overwrites, creates the
private directories and requires an empty view.

```sh
workspaced init -config CFG -root BACKEND -socket RUNDIR/plugin.sock -state STATE -view VIEW \
  [-log-file LOG] [-min-free-bytes N] [-max-backend-bytes N] [-user-quota auto|required|off] \
  [-checkpoint-depth 24] [-maintenance-every 8] [-maintenance-min-interval 60] \
  [-lock-timeout 600] [-publication-wait 3600] [-cleanup-timeout 30] [-log-max-bytes N] [-log-keep N] [-protect NAME]... \
  [-projects DIR] [-project-path PREFIX]... [-control SOCKET]
```

`root`, `state`, `view` and `projects` must be disjoint, and `socket`, `log_file` and `control` must lie
outside all of them; a base's path is checked against all of these. `user_quota=auto` reads the caller's quota
with `quotactl_fd(2)` on the backend's filesystem when its mount has a quota option, `required` always reads
it; both fail closed if the read fails or means nothing (bcachefs without quota answers with an all-zero
quota block, measured).

### Settings reference

Every key below is one this code reads: 39 in the daemon's config, 5 in the project file. The keys of retired
mechanisms (`publication_queue_max`, `speculation_depth`, `max_attempts`, `module_pin_retention_seconds`,
`worktree_reap_interval_seconds`, `worktree_layers`) are not accepted: a config carrying one is refused
naming the key. `TestSettingsAreDocumented` (`internal/engine/unit_test.go`) fails when a key the code
declares is missing here, has no default, or is listed under another source's section. "Default" is what
`init` writes or what the code substitutes when the key is absent or zero.


#### Daemon config keys

The JSON config file (config.go `Config`, strict: an unknown key is an error). `init` writes all of them with these values except where marked "not written".

| Key | Default | Effect |
|---|---|---|
| `root` | none, required | The OverlayFS backend: snapshots and the store id live here. |
| `socket` | none, required | The plugin's Unix socket, inside a private directory. |
| `state` | none, required | Snapshot head, leases, locks and counters. |
| `view` | none, required | The stable absolute path at which every build sees its tree. |
| `log_file` | `""` | JSON audit log; empty: stderr only. |
| `previous_log_file` | absent (never written by `init`) | Where the audit log was before `log_file` moved; `explain` and `logs` read its history too. |
| `log_max_bytes` | 16777216 | The audit log rotates at this size. |
| `log_keep` | 4 | Rotated audit logs kept. |
| `migrations_log_max_bytes` | 0 (means 1048576) | Bound of `<state>/format_migrations.log`: past it `identity.go:journalFormat` rotates it to `format_migrations.log.1` (one generation kept), so a migration step that keeps failing cannot grow it without bound. |
| `line_max_bytes` | 0 (means 1048576) | Bound of one pending output line an asyncWriter (ops.go) holds in memory while a child prints without newlines; past it the writer flushes what it has as one line ending in `[line truncated after N bytes]` and keeps going. |
| `checkpoint_depth` | 24 | A build whose parent chain reaches this many layers first flattens the parent into `flat-<parent>`. |
| `min_free_bytes` | 1073741824 | Free bytes (and user quota, when enforced) that must remain on the backend's filesystem before a build is admitted. |
| `default_reservation_bytes` | 1073741824 | Reservation floor of a ledger job kind other than worktree and folder. The daemon admits only worktrees (`default_worktree_reservation_bytes`) and folders (their cap), so no admitted request uses it now. |
| `default_worktree_reservation_bytes` | 268435456 | The same for a worktree never measured for its project; a worktree is booked for its whole life. |
| `max_backend_bytes` | 0 | Caps the snapshotter's own usage accounting; 0 disables the cap. |
| `user_quota` | `"auto"` | `auto` reads the caller's quota when the backend's mount has a quota option, `required` always reads it, `off` never does; a read that fails or means nothing fails closed. |
| `maintenance_every` | 8 | Every Nth admission runs a sweep. |
| `maintenance_min_interval_seconds` | 60 | Rate limit of the sweeps a low-space admission forces. |
| `maintenance_interval_seconds` | 300 | Cadence of the serving process's background sweep (maintenance.go `maintenanceInterval`, also the cap of its retry backoff) and the interval within which a low-space admission needs a sweep. |
| `lock_timeout_seconds` | 600 | Bounds every wait for the maintenance lock. |
| `publication_wait_seconds` | 3600 | Historic name of the long lock-wait bound (`LockWaitSeconds`): an `up`'s wait for maintenance after seeding, the projects, modules and worktree-chain locks. |
| `cleanup_timeout_seconds` | 30 | Bounds the RPCs issued while unwinding a failure. |
| `protect` | `null` (none) | Snapshot names every sweep keeps, with their ancestry. |
| `projects` | absent (unless set by `init -projects`) | Directory for service-owned source repositories and project records. Project operations require it. |
| `control` | `/run/overlayfs-pipeline/control.sock` | The daemon's control socket for clients; `init -control` writes it, `daemon` takes no `-control` flag. |
| `project_paths` | absent (never written by `init`; empty: no build path is allowed) | The directories under which a project file may put its build path and caches. |
| `shadow_root` | absent (never written by `init`; empty: `<dir of root>/shadow` when the store is not tmpfs, otherwise `projects`) | Holds each project's private repository of worktree engine state (`<project>.shadow.git`, 0700). |
| `max_clients` | 256 | Client requests the daemon runs at once; more are refused with exit 75 "busy". |
| `max_clients_per_uid` | 0 (means min(64, `max_clients`)) | Of those, how many one peer uid holds at once, so one client cannot fill every slot. |
| `read_only_clients` | 0 (means 16) | Slots kept beside `max_clients` for the read-only commands (`status`, `ps`, `logs`, `config`, `list`, `head`, `project`), so they answer while every other slot is taken. |
| `request_timeout_seconds` | 10 | Bounds how long a client may take to send its request line (and its client streams), then 75. |
| `reap_interval_seconds` | 60 | How often the daemon's reaper removes managed transient snapshots whose lease is free (also at start and after every request). |
| `sweep_timeout_seconds` | 60 | Bounds one sweep: past it the sweep stops removing, releases the maintenance lock and exits 75 with `left=N`. |
| `readonly_plugin_timeout_seconds` | 10 (0 or absent means 10) | Bounds each plugin call of `status`, `list` and `ps` (`plugin unresponsive: <op> timed out after N s`); raise it for a store whose Walk takes longer. |
| `restore_timeout_seconds` | 1800 | Bounds one project's restore (its seed) after a store loss; past it the restore is killed and retried by the next maintenance round. |
| `folders` | absent: `<directory of control>/folders` (`/run/<name>/folders` under the unit) | Where the service mounts agent folders (folder.go). |
| `fuse_overlayfs` | absent: the release's `bin/fuse-overlayfs` (where install.sh puts the fork) | The fork's binary the service mounts folders and verification folders with. |
| `quota_bytes` | absent (never written by `init`; 0: none configured) | The service's user quota on the backend's filesystem, written by `provision.sh -q` and re-applied by the unit at start; with `user_quota=required` a limit of 0 read while this is set fails closed. |
| `service_memory_max_bytes` | absent (never written by `init`; 0 means 16 GiB) | `memory.max` of the daemon's own leaf cgroup `<service>/daemon` (the daemon and its maintenance children; no swap and no `memory.high`, so a runaway daemon is killed at once and restarted instead of throttled for minutes). Admission reads the host's MemTotal and MemAvailable, and the unit's `MemoryMax` is a host backstop at 90 % of MemTotal (`deploy/provision.sh`). `status` shows `memory_limit_bytes` and `memory_current_bytes` of that leaf. |

#### Project file keys

`overlayfs-pipeline.yml` in the project's repository (project.go; strict, unknown keys are errors). The mount path is checked against `project_paths`. Git commit hooks belong to the project, not this file.

| Key | Default | Effect |
|---|---|---|
| `version` | none, required | `1`. |
| `project` | none, required | The project name, `[a-z0-9][a-z0-9-]{0,63}` (at most 64 characters). |
| `path` | none, required for folders | Absolute workspace mount path inside the sandbox, below an allowed `project_paths` prefix. |
| `folder` | absent: folders take the defaults of the `folder:` section below | Bounds the project's agent folders (`max_upper_bytes`, `trash_max_bytes`, `build_dirs`, `ignored_work`, ...; see "Agent folders"). |
| `restart` | absent: `unless-stopped` | `unless-stopped`: after a store loss the daemon restores a project that is up; `no`: it does not. |

```yaml
version: 1
project: example                    # [a-z0-9][a-z0-9-]{0,63}
path: /dev/shm/example/workspace     # absolute, below a configured project_paths prefix
restart: unless-stopped             # optional: unless-stopped (default) | no
folder:                             # optional; agent folders (folder.go)
  lease_idle_seconds: 300           # optional: a folder lease not renewed that long is free (default 300; 0: only when its holder exits)
```

## `git` — a checkout, imported by the service

`workspace git create [--git-root DIR] NAME DIRECTORY` imports the HEAD of DIRECTORY: the client packs the
objects and the service makes the canonical repository `<projects>/<name>.git`, with the imported commit as
`refs/heads/published`, and checks the tree out at `<git root>/NAME` (root: `--git-root` or
`$WORKSPACE_GIT_ROOT`, a directory under `project_paths`). `workspace git ls` lists the bases with the
caller's attachments to each; `workspace git rm NAME` removes one that none of the caller's containers
attaches (`down -project NAME -purge` on the daemon), and names the attaching folders and containers when it
refuses.

- **Submodules.** `git create` sends the submodule packs too; the service keeps a bare mirror per submodule
  path under `<projects>/<name>.modules/<path>.git`, pins each received commit at `refs/pipeline/<oid>`, and
  checks the tree out from those mirrors (no network, no URL from `.gitmodules`). `down -purge` removes the
  mirrors. A commit whose submodule commits are not all in the mirrors is refused.
## `overlay` — a directory, imported by the service

`workspace overlay create [--git-root DIR] NAME DIRECTORY` makes DIRECTORY a base of the overlay kind: the
client tars it (regular files, directories and symbolic links; a socket or device is refused, naming it) and
sends the tar with its length and sha256; the service stores it as the base's version and checks it out at
`<git root>/NAME` like a `git` base. The directory must be quiescent: it is copied, not mounted, so writes to
it during `create` are not part of that version; run `create` again for a new version. `workspace overlay ls`
and `workspace overlay rm NAME` are the `git` words over the same records (rm refuses while a container
attaches the base). A container attaches the base with `overlays:` beside or instead of `gits:`; the folder it
gets has no repository (`repo` and `repo_mount` are empty) and its writes are private as for any folder.

- **Durability.** A folder is pinned to the base's version at `up` (`<name>.<epoch>.dir-<N>`). The folder pass
  (every 60 s) has the fork's daemon snapshot a changed upper to `<private>/<name>/snapshots/<id>`; writes wait
  while it copies. A store loss brings the folder back on its version with the last snapshot's upper; one that
  was never snapshotted is marked lost. Sockets are copied as dead nodes. `folder ls` and `folder status` show
  the snapshot's time or "no snapshot yet", and why the last attempt failed (the previous snapshot then stays);
  both copies must fit on the disk beside `min_free_bytes` while one replaces the other.
- **What deletes changes.** `workspace down` keeps the folder and its changes; the next `up` reuses them.
  `workspace rm` refuses while the folder's upper holds changes (it names them), cannot be read or is lost.
  `workspace rm --discard`, `folder release ID` and the reaper delete the folder and its snapshot for good:
  nothing restores them. `folder release ID` has no such guard, only a live lease refuses it. The reaper takes
  an idle folder only when its upper holds nothing outside the build directories.

- **Versions and generations.** The published commit is the version. A snapshot is named
  `<name>.<epoch>.git-<oid>`, and a folder's base is the nearest generation of its commit (first-parent
  walk); sweeps and `remove` protect a base's generation for every base that is up.
- **Restart.** After a store loss the daemon re-seeds a base that is up (and only that) from its canonical
  repository; `restart: no` in the base's file opts out. `down` is never brought back.

## `cache` — a socket of an operator-run service

`workspace cache create NAME SOCKET` records the operator's statement that every container naming the socket
may use it; `workspace cache rm NAME` forgets the name. A cache is not a base: nothing is copied. A
registered socket that is no longer the same inode, a path that is not a socket, and the service's own
control socket (under any alias: symlink, `..`, hard link, bind) are refused. Every container naming one
cache reaches the same service, so one container's results serve the others — and one container can poison
them; the cache service's own access control is the only limit.

## Containers

A document defines one container. Workspace consumes only `gits`, `overlays` and `caches`; every other field goes to the
native bubblewrap configuration API unchanged, and nothing here is a copy of the bwrap option list. The
document is validated by `bwrap --check` before anything is reserved; a native field error is bwrap's, a
missing base is Workspace's. `up --bwrap BIN` (or `$BWRAP_BIN`) chooses the bubblewrap binary; the default is
the release's `bin/bwrap`, a build that has `--check` and ships in every release.

```yaml
from: host
gits:
  - {name: src, target: /work/src}
overlays:
  - {name: data, target: /srv/data}
caches:
  - {name: cc, target: /run/cache/redis.sock}
options:
  - {ro-bind: [/usr, /usr]}
  - {symlink: [usr/bin, /bin]}
  - {symlink: [usr/lib, /lib]}
  - {symlink: [usr/lib, /lib64]}
  - {proc: [/proc]}
  - {dev: [/dev]}
command: [/bin/sh, -c, 'cd /work/src && git status --short && exec sleep infinity']
```

- **One layer per attachment.** An attachment is a folder: a private upper over the base's snapshot, owned
  by the caller, id `w` + the first 20 hex of sha256(uid, container, attachment). Kept by `down`, reattached
  by the next `up` of the same name; two containers never share a writable layer, and a retained container's
  attachment set cannot change.
- **`up`, `down`, `rm`.** `up` validates the document, takes `NAME.lock`, refuses a second running instance,
  writes the record (`$XDG_STATE_HOME/overlayfs-pipeline/workspaces/NAME.json`), creates missing folders,
  starts unit `overlayfs-workspace-NAME.service` in the caller's systemd user manager (`systemd-run --user`),
  leases every folder on the unit's main pid, then releases `run-container`, which renews the leases, checks
  it holds them, binds and spawns, and reports ready. Any failure before that: the unit is stopped and waited
  for, the leases dropped, the folders this attempt created released, the record restored. `run-container`
  gives up when `up` dies before releasing it. `down` stops the unit, waits until it is inactive, then drops
  any lease left. `rm NAME [--discard]` removes a stopped container's record and folders and never its bases;
  a folder whose last shadow does not prove it clean (clean index and working tree, no Git or ignored work)
  is refused unless `--discard` is given.
- **`logs`, `ps`.** `logs NAME` prints the container's own stdout, stderr and exit result from the file its
  unit appends to (`<runtime>/NAME.log`); `ps` lists the caller's containers with their state and attachments.
- **Inside the container.** Everything runs as the caller. A `git` attachment's repository is bound at its
  target and `/git-store/objects` read-only beside it, so `git status`, `git add` and `git commit` work
  there and the repository's own hooks run. The agent channel is at `/run/agent.sock`
  (`$BUILD_SNAPSHOTTER_AGENT`): `workspace agent status|ls|explain|undelete|sync`, run inside the container.
  `undelete` restores a file the rechain dropped; `sync` sends the folder's new Git objects to the service so
  recovery and rechain see them. A `cache` attachment is that socket bound at its target; connecting
  ignores a read-only mount, so the bind does not limit what a client sends.
- **Refusals are explicit.** A missing base, a changed attachment set on a retained container, a malformed
  native field, a unit that fails to start: each fails `up` before the payload runs, and nothing of the
  failed attempt is left behind.

Tests: `tests/workspace_acceptance.py` (it needs `--bwrap-bin`, and its shared-cache part also a
`--redis-server`, a `--storage-helper` and a `--demo-home`), and the Go tests in `internal/engine` with the
recorded formats in `tests/engine/testdata`.

## Agent folders

A folder is the private writable layer of one attachment, and the unit of everything the agent does.
`workspace up` creates, leases and releases it; through the control socket an operator can act on one
directly: `workspace folder create --project P [--name N] [--base REV]`, `folder ls [--json]`,
`folder release ID`, `folder lease ID [--pid PID] [--label L]`, `folder unlease ID [--pid PID]`,
`folder rechain ID [--base REV] [--json]`, `folder status ID` (also prints the folder unit's state, so it
needs the caller's user manager).

The project file's optional `folder:` block bounds a base's agent folders (see the settings reference):

```yaml
folder:
  lease_idle_seconds: 300   # optional: a lease not renewed that long is free (default 300; 0: only when its holder exits)
```

- **Rechain.** An agent's commit moves the folder's view onto the base's newest version by a three-way merge
  in Go (`internal/engine/folder_rechain_go.go`); the folder pass reconciles and later settles it. Conflicts
  are reported, never resolved silently.
- **Durability.** A folder's state is a shadow commit in `<base>.shadow.git`. Store loss restores a folder
  from its shadow (see "Store lost and restart policy").
- **Reaper.** An idle folder is removed only when clean: its shadow says clean index and working tree and no
  Git or ignored work.

## Operations

The service maintains itself. A background loop sweeps every `maintenance_interval_seconds` (and on
`state/maintenance.request`); every `maintenance_every`-th admission only *asks* for a sweep, a low-space
admission asks too (at most once per `maintenance_min_interval_seconds`, and may be refused 75 while the
sweep it asked for still runs); a reaper removes every managed transient (`build-`, `ckpt-`, `arch-`,
`rest-`) whose lease is free, at start, after every request and every `reap_interval_seconds`; a recovery
pass finishes interrupted ups, purges, archives and releases, and sweeps atomic temporaries, Git locks,
incoming packs and quarantines. Nothing above needs a command.

| Operator command | What it does |
|---|---|
| `workspace status [-json]`, `explain [-full-argv] REQUEST\|COMMIT`, `service-logs [-project P]` / `service-logs REQUEST`, `list [-usage]`, `head` | Through the control socket: state, one request's history and transcript (stored per request; `-full-argv` reads the argv file, which only the service can read), the service's audit records, the inventory, the published generation. |
| `workspace sweep [ROOT...]` | The plan: names a sweep would reclaim. A bare plan refuses when it has no root at all (no head, no `protect`, no base generation, no argument) unless `-everything`. |
| `workspaced sweep -apply [-everything]` | Reclaim what the plan lists. Through the control socket `-apply` is refused: it is the service's own work on its own machine. |
| `workspaced remove [-apply] NAME` | Delete one committed leaf that is not a root and not leased; dry run by default. |
| `workspaced archive -o FILE NAME` / `workspaced restore -i FILE [-head [-expect OLD]] NAME` | Tar of the merged view (sha256 printed) and a restore into a new snapshot, optionally publishing it as head by compare-and-swap. Both check space first. |
| `workspaced pin NAME -- cmd` | Keep NAME (existing or not yet committed) from sweep/remove while cmd runs. |
| `workspaced pause -reason TEXT` / `workspaced resume` | Stop admissions; maintenance still works. |
| `workspaced generation -project P` | The base's generation: the snapshot of the nearest first-parent ancestor of the published line within the current epoch. |
| `workspaced down -project P [-purge]` | Mark a base down (`workspace up --source` brings it back); `-purge`, the operator's, also deletes its canonical repository and stored file. |

Leases on the snapshot store: every build (`build-<id>`) and every checkpoint, archive and restore transient
takes one; the file is `<state>/leases/<prefix>-<32hex>.lease`, and a sweep or the maintenance pass drops one
whose snapshot is gone and nobody holds.

## Install, provision, unit, releases

- **Provision** (`deploy/provision.sh -n NAME -c CLIENT -q KIB -w STORE [-s STOREROOT]`): the user, group and
  linger, the home, `projects`, log, private state, store, quota, config (`workspaced init`), and the unit
  rendered from `deploy/overlayfs-pipeline.service`.
- **Install** (`install.sh [--activate] PREFIX`): builds `git archive HEAD` into
  `PREFIX/releases/<commit12>/` — `workspaced`, `workspace`, `bin/fuse-overlayfs` and `bin/bwrap` from the
  pinned submodules, `SHA256SUMS`, and `bin/SHA256SUMS` — then verifies and points `PREFIX/current` at it.
  `workspace up` runs the release's `bin/bwrap` unless `--bwrap` or `$BWRAP_BIN` names another one.
- **Handover** (`install.sh --activate` runs `workspaced handover PREFIX` after the symlink; `systemctl
  reload` runs the same command): the serving daemon verifies the new release, starts it with the listening
  sockets and their locks passed by descriptor, the successor reports `READY=1`, and the old one stops
  accepting, finishes its requests in flight and exits. A daemon from before socket handover writes no pid
  file and is not signalled: it needs one `systemctl restart`, which cuts requests in flight.
- **Rollback** (`install.sh --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX`): re-points
  `current` (default the release `previous` names) and restarts the unit, which cuts requests in flight.
  Refused: an unknown release, one that fails its `SHA256SUMS`, one from before `check-state`, and one whose
  `workspaced check-state -config FILE` does not accept the state on disk. A failed restart switches back.
- **The unit** (`deploy/overlayfs-pipeline.service`): `ExecStartPre` creates the store, view and
  `/run/<name>-folders`, runs `check-quota-mount`, re-applies the quota and verifies `PREFIX/current`
  against its manifest; `ExecStart` is `@PREFIX@/current/workspaced daemon -config …/config.json`;
  `ExecReload` is the handover; `ExecStartPost` waits for the control socket; the daemon's own leaf cgroup
  gets `service_memory_max_bytes` and no swap.

## Deploying

What the installing host needs: the forks' build tools (`install.sh` looks for them first and names a missing one),
pkg-config, a C++23 compiler (GCC 14 suffices) and the development files of libcap, libyaml and zlib, for the
invoking user's builds of the two forks; and, when PREFIX is root's,
a Go toolchain at `/usr/bin/go` (root's PATH there is `/usr/bin:/bin`, so `/usr/local/bin/go` is not found).
`provision.sh` needs `setquota` and a store filesystem mounted with `usrquota`. `/dev/shm` has it only when the
kernel is built with `CONFIG_TMPFS_QUOTA`, which Debian 13's is not: there give `-s STORE` on another
filesystem, e.g. an ext4 made with `mkfs.ext4 -O quota` and mounted with `usrquota` from `/etc/fstab`.
It also needs a user bus in the service user's systemd manager (Debian: the package `dbus-user-session`)
and `user_allow_other` in `/etc/fuse.conf`; `provision.sh` refuses a host without either, naming it.
The service creates each base's build path below the `-w` directory, so its user must be able to create there:
a directory it owns, not one inside a 0700 home. After `provision.sh` added a client
to the group, the client needs a new login session (a multiplexed SSH connection is still the old one), and its
systemd user manager, which runs the container units, must start again: `systemctl restart user@UID.service`
(this stops everything that manager runs) or a reboot. Until then `up` ends with `lease refused: ...
control.sock: connect: permission denied`. A `provision.sh` run that changes the config of a running service
says so; the daemon reads the config only at its start, so restart the unit.

A service runs a release, never this working tree: `./install.sh [--activate] PREFIX` builds `git archive HEAD` into the immutable `PREFIX/releases/<commit12>/` (`workspaced`, `workspace`, `SHA256SUMS`, and the forks as `bin/fuse-overlayfs` and `bin/bwrap` with `bin/SHA256SUMS`); when PREFIX is not writable everything after `git archive` happens as root in a 0700 stage through `/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin` (sudo on this host keeps the caller's PATH; every deployment script calls root this way), root's own module cache `PREFIX/.gomodcache` (downloaded and verified against go.sum and the checksum database; needs network) and build cache `PREFIX/.gocache`. SHA256SUMS is written by the build step itself: it detects changes made after the install, nothing earlier. `--activate` verifies the release against its SHA256SUMS, then renames the symlink `PREFIX/current` to it; the unit checks `PREFIX/current` against its SHA256SUMS in `ExecStartPre` (a modified release does not start) and execs `PREFIX/current/workspaced`. `workspaced -version` prints `commit= built= state_format= testhooks=`; `status` prints `release`, `daemon_pid`, `daemon_release`, `daemon_started`, `daemon_uptime_seconds` (from `<state>/daemon.json`, written at the daemon's start) and `state_format_version`; a state whose `<state>/format_version` is not this release's format is refused by every command. Upgrading is `install.sh --activate PREFIX`: after the symlink it runs `workspaced handover PREFIX`, which sends SIGUSR2 to the serving daemon (named by `CONTROL.pid`) of every pipeline running `PREFIX/current/workspaced` (`systemctl reload` runs the same command; if the pid file names a daemon that has handed over already, the request follows its record to the successor). That daemon first verifies the target release against its SHA256SUMS and checks that it has `handover` (otherwise it refuses: a release from before handover, e.g. a rollback to one, needs a restart), then starts the release `PREFIX/current` names now and passes it the listening control and plugin sockets and their locks by descriptor; the new daemon reports `MAINPID=`/`READY=1` to systemd (`NotifyAccess=all`; the unit stays `Type=simple` with an `ExecStartPost` that waits up to 60 s for the control socket, so a release from before handover still starts under it) and accepts; the old one stops accepting, finishes every request in flight, stops its plugin server gracefully and exits 0. The new daemon's plugin server opens the metadata store when the old one has closed it. Nothing is cut and clients connecting meanwhile are served by the new daemon. The outcome is printed per daemon (`handover CONTROL: pid OLD finishes its N requests in flight, then exits; pid NEW (EXE) serving`) and recorded in `CONTROL.handover`; a new daemon that exits before accepting (or does not accept within 120 s) is killed and the old one keeps serving (exit 1); a successor running another release than `PREFIX/current` names when the command ends is reported as a failure. `KillMode=control-group`: a stop during a drain sends SIGTERM to both daemons, so both terminate their requests with cleanup. A daemon from before socket handover writes no `CONTROL.pid` and is not signalled (`handover` and `systemctl reload` fail naming this): it needs one `systemctl restart`, which, like stop, terminates requests in flight. Systemd socket activation was not used: systemd stops a service before starting it again, so the new release would wait for the slowest request in flight. Every activation records the release it replaces as the symlink `PREFIX/previous`. Rolling back needs no source tree: `./install.sh --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX` re-points `current` to RELEASE (a `<commit12>` under `PREFIX/releases`; default the one `previous` names) and `previous` to the release left, then restarts the unit (default `overlayfs-pipeline`; `none` leaves it to the operator). The rollback restarts the unit rather than handing over (a target may predate handover), so it cuts requests in flight. Refused, with `current` unchanged: an unknown release, one that fails its SHA256SUMS, one from before `check-state`, and one whose `workspaced check-state -config FILE` (default `/var/lib/<unit>/config.json`) does not accept the state on disk; a missing state directory is refused, not read as format 0. When PREFIX needs root, `--config` and `--unit none` are refused and check-state runs as the unit's user; check-state only reads (no audit log, no lock). A failed restart switches `current` and `previous` back. `from` is what `current` pointed at when it was switched. check-state accepts the state format `STATE/format_version` of its own release or older (the daemon migrates older at its start) and refuses newer. It prints `from -> to` and the next step (check the service; undo with `--rollback FROM`).


### Store lost and restart policy (R7)

- `init` writes a store id into the backend (`<root>/.store-id`) and the state (`<state>/store-id`). Before it listens, the daemon compares them. On a mismatch (the store's tmpfs was cleared, e.g. a reboot) it:
  - records the time (`<state>/store-lost-at`);
  - resets the state that pointed into the store (head, admissions, leases, mount points);
  - reads the quota;
  - writes the new id last (a daemon killed at any step repeats this).
- **Restart policy** (project file key `restart:`, as compose's): `unless-stopped` (the default) or `no`. `up` stays the operator's manual action, and `down` means "not running, do not bring back".
- For a restartable project that is up, the daemon restores missing workspace runtime from the recorded Git source, without running project builds or commit hooks. A restore does not move the source ref or change the epoch.
- Restores are per project. While one is pending, workspace requests that need the missing runtime are refused (75); read-only requests stay available. Failed restores are visible in service status and retried by maintenance; `up` is the operator's explicit retry.
- With `restart: no`, the service does not restore the project's runtime automatically.
- `up`, `down` and a restore never wait for one another: while one holds the project's up lock, the others end with 75 naming its operation, pid and start time. `ps` shows it as `bringing up, pid N, since T`.
- Maintenance drops a lease nobody holds whose snapshot no longer exists, and audits it.
- `quota_bytes` (set by `provision.sh -q`) is re-applied by the unit at every start. With `user_quota=required`, a quota that reads no limit fails closed with 75.

## Lifecycle rules the code enforces

- Reclaiming storage goes only through `sweep` (records, then directories without a record) or `remove`; never `rm` in the backend or the state directory. Guards against a cleanup that deleted service files: `serve` refuses a backend whose `metadata.db` is gone. What a sweep protects is head, config `protect`, given roots, held leases and every project's generation, derived from its canonical repository at sweep time, so no protection record can go stale.

- Leases: every build (`build-<id>`) and every checkpoint/archive/restore transient (`ckpt-`, `arch-`, `rest-`) holds a flock in `state/leases`, inherited by the namespace. A record whose lease is free is abandoned and sweepable; a SIGKILLed client is reclaimed by the next sweep.
- Maintenance lock (`state/locks/maintenance.lock`): sweep and remove hold it exclusively; builds hold it shared only around name resolution + Prepare and around Commit. A sweep never waits for a running build. Waits are bounded by `lock_timeout_seconds`; the refusal names the holder pids.
- Admission: every `maintenance_every`-th build sweeps; low space forces a sweep at most once per `maintenance_min_interval_seconds`; a failing sweep is logged and does not block; insufficient space afterwards refuses with exit 75 naming the failing check. A build's own `-generation` parent is protected from the sweep its admission runs. Other non-root bases are collectable: protect long-lived ones with `-protect` or config `protect`.
- Head: `state/head` names one committed snapshot; only `restore -head` moves it, by compare-and-swap under `state/publish.lock` (`publishHead`). Leftovers of a previous release under `state/locks/` are neither read nor written; `projects/<p>.live`, which nothing writes now, is removed only by `down -purge` with the project.
- Lease acquisition verifies the locked inode and retries at most 6 times with exponential backoff when a concurrent sweep prunes the file.
- Checkpoint: at `checkpoint_depth` layers the merged view is copied once into `flat-<parent>` (per-parent lock), after checking space for the chain's stored usage.
- OverlayFS in a user namespace leaves `work/work` with mode 000; `serve` restores owner access before Remove/Cleanup, which otherwise left backend directories without records.

## Migrating an installation of an older binary

Worktree mode is retired, and so is its migration: a project file with a `worktree:` section is refused (an
unknown key), `folder adopt-worktree` no longer exists, and the engine reads no legacy worktree state. This
release does not migrate a state directory of an older layout either: a record it cannot read is refused
naming it, and a deployment starts with a fresh store. Between releases of this format, `install.sh
--activate` hands the serving daemons over without cutting a request (see "Install, provision, unit,
releases").

## Folder leases

A sandbox that works in a folder holds it through a lease that the service records in the folder's record (design S5, folder_lease.go).

- `folder lease ID [--pid PID] [--label L] [--json]` records the holder: pid, its start time from `/proc/<pid>/stat`, uid, label. The default `--pid` is the client's parent. The pid must exist and belong to the caller (the operator may name any). A live lease of another holder is refused, naming the holder; the same holder (same pid and start time) renews it.
- `folder unlease ID [--pid PID]` drops the lease. While the lease is live, only its holder or the operator may drop it.
- `folder release ID` refuses while a live lease exists and names the holder.
- The folder pass does not reap a leased folder: its entry says `kept: leased by ...`, and an audit line records it.
- `folder ls` shows the holder (`leased pid ... (not reaped, not released)`, or `lease free: <why>`). `folder ls --json` has `lease: {pid, start, uid, label, at, renewed, idle_seconds, live, expired}`.
- A lease is free, and treated as absent, when its holder pid is gone, when the pid was reused (different start time), or when it was not renewed within `folder.lease_idle_seconds` (default 300; 0: no time expiry).
- Client requests run in their own PID namespace with their own `/proc`, so the daemon reads the processes a `folder` request may ask about (its `-pid` and every recorded holder) in the host's namespace and passes them in `BUILD_SNAPSHOTTER_HOST_PROCS`. A holder in a PID namespace the daemon does not share is refused as not existing.

## Kernel permissions and the threat model

The store (`/dev/shm/overlayfs-pipeline`, 0700), the private state and plugin socket
(`/var/lib/overlayfs-pipeline/private`, 0700), the audit log and transcripts
(`/var/lib/overlayfs-pipeline/log`, 0750, files 0640) and the canonical repositories
(`/var/lib/overlayfs-pipeline/projects/<p>.git`, group-readable) belong to the service;
`/var/lib/overlayfs-pipeline` is `root:overlayfs-pipeline 0750` and the config `root:overlayfs-pipeline 0640`,
so the service can neither change nor rename over it. A base's build path is an empty 0700 mount point: trees
live only in snapshots. The service has its own user quota on the backend, which admission reads. Clients
read the canonical repository with `-c safe.directory=<repo>`.

Boundaries that are not enforced, and are stated instead: one uid means no authentication (above); a cache
attachment is one trust domain shared by every container that names it; arguments are visible in the process
list to every uid, so pass secrets in a file; a tmpfs backend loses work on reboot, and the saved shadow is a
bound, not a backup. **argv is not a place for secrets.**

## Developer reference

- **Build tags.** `testhooks` builds the hooks into the binary (`hooks_test_build.go`); a release has none
  (`hooks_release.go`: every hook reads `""`, `journal-points` prints `none-in-release`, and `scrubEnv` strips
  every `*_TEST_*` variable from what the daemon runs). `integration_test.py` refuses a binary whose
  `-version` lacks `testhooks=on`.
- **Test hooks** (test build only): `BUILD_SNAPSHOTTER_TEST_KILL_AT`/`KILL_ONCE`/`STORE_KILL_AT` (kill
  points, exported by `workspaced journal-points`), the pause points (`PAUSE=NAME:DIR`), `ALLOCATE`,
  `BOOT_ID`, `PLUGIN_SILENT`, `FS_READ_WRITE_PROBE`, and the file hooks under `test-hooks/`. A hook with no
  setter in this tree was removed; add one only with the scenario that uses it.
- **Suites.** `go test ./...`; `integration_test.py` (every scenario; `-k` one); the acceptances under
  `tests/` (`folder_acceptance.py`, `folder_s3_acceptance.py`, `workspace_acceptance.py`,
  `agent_sandbox_acceptance.py`, `fuse_overlayfs_regress.py`) run by scenarios or by hand; the mutation
  drivers `deploy/negative-controls.py`, `tests/folder_mutants.py`, `tests/folder_s3_mutants.py` and
  `tests/agent_sandbox_mutants.py`: a mutant must make its witness fail, and the no-op control must not.
- **Host paths.** `tests/scratch_paths.py` is the one rule; `internal/engine/host_paths_test.go` refuses a
  literal host path in tracked code (a comment may still name the host a measurement was taken on).
