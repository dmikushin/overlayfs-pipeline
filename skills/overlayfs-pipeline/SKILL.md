---
name: overlayfs-pipeline
description: Develop and operate OverlayFS workspaces for Git projects, including workspace containers over named volumes, workspace lifecycle, snapshot and layer retention, worktree import, and incident recovery.
---

# OverlayFS pipeline

`build-snapshotter daemon` supplies copy-on-write workspaces for projects declared by `overlayfs-pipeline.yml`. The engine binary run as `workspace` starts native bubblewrap containers whose named volumes are those projects, each attachment a private folder. Git runs the project's own commit hooks; the service neither verifies nor publishes Git commits.

`README.md` at the repository root is the overview (architecture, install, quick start, threat model); this document is the operational reference. Before changing lifecycle or publication, read the commit history of the code you change (`git log -S`). Separate independently reproduced defects from hypotheses and record evidence against the exact revision.

- Run project builds and ordinary Git commands inside the workspace. Preserve active leases and their ancestry; remove unneeded snapshots through the snapshotter API, leaf first. Do not delete backend directories or active workspace state directly.
- Use a disposable backend, socket, and Git fixture for tests. Never aim a test at a live service.
- For lifecycle changes, reproduce the failure first. Test normal operation, interruption, low space, and recovery; verify shared source layers are reused and retained storage stays bounded. Report component, operation, cause, and tested outcome. Keep an audit trail with job, snapshot, and Git identifiers.
- The coordinator owns live deployment and any changes to shared refs. Do not restart workers, migrate live storage, or push without authorization.

## Build and test

```sh
GO111MODULE=on go build -tags testhooks -o OUT/build-snapshotter ./cmd/workspace   # OUT: any directory outside the checkout; test build for integration_test.py; install.sh builds the release without hooks
GO111MODULE=on go test -count=1 ./...                                                                # unit: mountinfo, dqblk, config nesting, lease retry
python3 integration_test.py OUT/build-snapshotter                     # every scenario: project, folder and review_* service-review regressions; the ones that mount or suspend a filesystem (SmallFS's tmpfs, the OOM units, the dstate devices) need passwordless sudo
python3 integration_test.py BINARY --via-daemon                         # same, `daemon` instead of `serve`; client commands through the control socket
python3 integration_test.py BINARY -k compose_path_only                # workspace-only registration
python3 integration_test.py BINARY -k repo_layout                       # repository layout, README sections, deny-list in documents
python3 integration_test.py BINARY -k engine_has_no_project_identifiers # deny-list over engine sources and documents
deploy/selftest-isolation.sh --negative                                 # real disposable system user (sudo): kernel-permission checks + their negative controls
deploy/negative-controls.py MUTDIR [NAME...]                                    # one mutant per protection; its scenario must fail
```

The folder scenarios need the fork's fuse-overlayfs (`$WT_TEST_FUSE`; the default, the build for the submodule commit HEAD records, is `SCRATCH/fuse-build/fuse-overlayfs-<commit>` (`tests/scratch_paths.py`, where SCRATCH is `$OVERLAYFS_PIPELINE_SCRATCH`, default `CHECKOUT/.scratch`; `python3 tests/scratch_paths.py` prints the defaults); built by `deploy/build-fuse-overlayfs.sh SCRATCH/fuse-build`; `tests/fuse_overlayfs_regress.py BINARY` must pass 24/24) and copy `tests/legacy_wt.py` (the predecessor tool `wt` reduced to the `create` and `status` the fixture needs) as the old-style fixture (the legacy worktrees `folder adopt-worktree` migrates). Each scenario runs its own `serve` in a private `/dev/shm/bs-*` directory (real files, no symlinks) and removes it; `quota_reading` additionally uses a temporary directory under `$BS_DISK_TMP` (default SCRATCH) to check a filesystem without quota accounting. The maintenance scripts (`deploy/selftest-isolation.sh`, `deploy/negative-controls.py`) take their host paths from SCRATCH too; `cmd/workspace/host_paths_test.go` refuses a host's home directory in the code of tracked files. `--containerd` adds the proxy-plugin check; containerd usually cannot start as an unprivileged user, so it is skipped by default. Every safety mechanism needs a negative control: remove the mechanism and show the matching scenario fails.

## Configuration

The binary has no built-in paths. Every command reads the JSON config named by `-config` or `$BUILD_SNAPSHOTTER_CONFIG`; unknown fields and invalid values are rejected. `init` writes one (never overwrites, creates private directories, requires an empty view):

```sh
build-snapshotter init -config CFG -root BACKEND -socket RUNDIR/plugin.sock -state STATE -view VIEW \
  [-log-file LOG] [-min-free-bytes N] [-max-backend-bytes N] [-user-quota auto|required|off] \
  [-checkpoint-depth 24] [-maintenance-every 8] [-maintenance-min-interval 60] \
  [-lock-timeout 600] [-publication-wait 3600] [-cleanup-timeout 30] [-log-max-bytes N] [-log-keep N] [-protect NAME]... \
  [-projects DIR] [-project-path PREFIX]... [-control SOCKET] [-worktree-layers DIR]
```

`root`, `state`, `view`, `projects` (canonical repositories and project records for `daemon`) and `worktree_layers` (the retired worktree mode's chains; see the settings reference) must be disjoint, and `socket`, `log_file` and `control` must lie outside all of them. A project's workspace path is checked against all of these (`pipelineDirs`).

`user_quota=auto` reads the caller's quota with `quotactl_fd(2)` on the backend filesystem when its mount has a quota option (per-mount or super options), `required` always reads it; both fail closed if the read fails or is meaningless. The effective limit is the smaller non-zero of the soft and hard block limits. A reply with no limit and no accounted space is treated as meaningless, not unlimited: bcachefs without quota answers success with an all-zero dqblk (measured). `max_backend_bytes` caps the snapshotter's own usage accounting (0 disables it); it scans active uppers on every admission, measured at about 0.85 s for an active build holding 200,000 files (4 µs per file), so keep it off on hosts whose quota already bounds the backend.

## Commands

| Command | Purpose |
|---|---|
| `serve` | Upstream containerd OverlayFS snapshotter over gRPC. One server per socket (lock file); a stale socket left by a killed server is replaced. Reclaims orphaned backend directories at start. Refuses to start when `metadata.db` is missing or empty while `snapshots/` holds directories: an empty store reuses ids from 1, and the first Prepare collides with directory 1 and its failure path deletes it (measured). |
| `run -commit NAME [-generation G] [-protect R]... -- cmd` | (internal) What `up` and the store-loss restore run to materialize a volume's source checkout as the committed snapshot NAME. Validation (missing parent, existing name: exit 1/2 without counting or sweeping), admission, then the command in a private namespace at `view`; on exit 0 the result is committed as NAME, otherwise discarded. |
| `status [-json]` | Head, pause flag, counter, last sweep, record counts, backend directories, held leases, space and quota. |
| `list [-usage]`, `head` | Inventory; published generation. |
| `sweep [-apply] [-everything] [ROOT...]` | Plan (default) or reclaim everything not reachable from head, config `protect`, the given roots, or a held lease. Refuses an empty root set unless `-everything`. |
| `remove [-apply] NAME` | Delete one committed leaf that is not a root and not leased. Dry run by default. |
| `archive -o FILE NAME` / `restore -i FILE [-head [-expect OLD]] NAME` | Tar of the merged view (sha256 printed); restore into a new snapshot, optionally publishing it as head by CAS (`-expect OLD`). Both check space first (archive: on the backend's filesystem the full admission check, elsewhere free space for the chain's stored usage). |
| `pin NAME -- cmd` | Keep NAME (existing or not yet committed) from sweep/remove while cmd runs. |
| `pause -reason TEXT` / `resume` | Operator stop for admissions; maintenance still works. |
| `check-quota-mount PATH` | The B9 precondition `provision.sh` and the unit's `ExecStartPre` run: exit 0 when the filesystem holding PATH is mounted with `usrquota`; otherwise exit 1 printing the `/etc/fstab` line with `usrquota` added (without it `setquota` fails and every build would be refused with 75). |
| (snapshot jobs) | The mount worker uses util-linux `nsenter` on the host. Workspace containers are separate: the engine binary run as `workspace` starts them as the caller. |
| `daemon` | The service (below): runs `serve` in process, serves clients on the config's `control` socket, and runs client requests as itself. |
| `up [-f FILE] [--source REPO]` | Register or update a workspace project. The client sends its configuration and, with `--source`, the Git objects for the source checkout's HEAD. For an existing project, `up --source` accepts only a fast-forward of the service's source ref. The service prepares a source-only snapshot; it does not run project build commands or commit hooks. |
| `down -project P` / `down -project P -purge` | Stop the project; `up` brings it back. The operator-only `-purge` removes the project's stored data and refuses while the project still has folders. |
| `ps`, `config [PROJECT]`, `logs [PROJECT]` | One line per project (state, epoch, published OID, generation); the stored file; the project's last 200 audit records. |
| `explain [-full-argv] REQUEST\|COMMIT`, `logs [-full-argv] REQUEST` | What happened to one request (who, when, command, phase, outcome, cause, snapshot; a client that left: `client_gone`), or one line per request that carried a commit; every audit record of one request plus its transcript (what its client was shown on stderr; for an `exec` request in an audit log of a previous release, the command's own output went to the client and was not retained), uncapped. Command lines show only command, project and argument count; `-full-argv` shows them (each argument cut at 200 bytes on a UTF-8 boundary) and is itself recorded (`event=full_argv`). The group-readable audit log (0640) holds a command line only as `{command, project, args: count, commits, ref}`; the full list is in `<log>-argv.jsonl` next to it (0600, the service's only, same rotation), which `-full-argv` reads. The engine does not echo arguments; as defense in depth, for an `exec` request recorded by a previous release (no client can send `exec` now), every positional argument of 4 bytes or more that is not a flag and not the project's name is replaced by `<arg#N>` in the free-text fields of decoded records (`msg`, `error`, `line`, ...) and in non-engine lines of the transcript; the engine's own fields (component, op, project, snapshot) are never rewritten (1-3 byte arguments are kept, they would mangle every line). Engine messages quote a client string only up to 64 bytes. **argv is not a place for secrets**: it is visible in the process list to every uid on the host, and the engine cannot scrub a secret that a build tool prints itself; pass secrets in a file. History at the config's `previous_log_file` (set by provision.sh when it moved the log out of `private/`) is read too. Every request prints `build-snapshotter: request ID` first, and every refusal carries the ID. |
| `folder create --project P [--name N] [--base REV]`, `folder ls --json`, `folder release ID`, `folder status\|rechain\|lease\|unlease ID`, `folder adopt\|adopt-state` | Create, adopt, list, release and maintain agent folders (the private per-container layers). `workspace up` creates or reattaches the folders of a container. A live lease prevents release. |
| `project -project P` | Print the canonical repository and the published ref (for clients that fetch it). |
| `generation -project P` | (operator) The project's generation: the snapshot of the nearest first-parent ancestor of the published line with one in the current epoch. Sweeps and `remove` protect it for every project that is up. |

### Settings reference

Every key below is one this code reads: 45 in the daemon's config, 5 in the project file. `TestSettingsAreDocumented` (unit_test.go) fails when a key the code declares is missing here, has no default, or is listed under another source's section. "Default" is what `init` writes or what the code substitutes when the key is absent or zero, as the code reads it.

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
| `publication_queue_max` | absent (never written by `init`) | Accepted and ignored: the key of the retired `run -publish` reservation queue, kept only so a config written by the previous release still loads; nothing reads it. |
| `speculation_depth` | absent (never written by `init`) | Accepted and ignored: the key of the retired landing train, kept only so a config written by the previous release still loads; nothing reads it. |
| `cleanup_timeout_seconds` | 30 | Bounds the RPCs issued while unwinding a failure. |
| `protect` | `null` (none) | Snapshot names every sweep keeps, with their ancestry. |
| `projects` | absent (unless set by `init -projects`) | Directory for service-owned source repositories and project records. Project operations require it. |
| `control` | `/run/overlayfs-pipeline/control.sock` | The daemon's control socket for clients; `init -control` writes it, `daemon` takes no `-control` flag. |
| `project_paths` | absent (never written by `init`; empty: no build path is allowed) | The directories under which a project file may put its build path and caches. |
| `worktree_layers` | absent (never written by `init`; empty: no worktree mode) | Where the retired worktree mode kept its layer chains and registry; nothing writes it now. It stays one of the pipeline's directories so no project path lands on the lowers of legacy worktrees awaiting `folder adopt-worktree`, and a store-loss record still names the worktrees its registry lists. `init -worktree-layers` creates it setgid 2750. |
| `shadow_root` | absent (never written by `init`; empty: `<dir of root>/shadow` when the store is not tmpfs, otherwise `projects`) | Holds each project's private repository of worktree engine state (`<project>.shadow.git`, 0700). |
| `max_clients` | 256 | Client requests the daemon runs at once; more are refused with exit 75 "busy". |
| `max_clients_per_uid` | 0 (means min(64, `max_clients`)) | Of those, how many one peer uid holds at once, so one client cannot fill every slot. |
| `read_only_clients` | 0 (means 16) | Slots kept beside `max_clients` for the read-only commands (`status`, `ps`, `logs`, `config`, `list`, `head`, `project`), so they answer while every other slot is taken. |
| `request_timeout_seconds` | 10 | Bounds how long a client may take to send its request line (and its client streams), then 75. |
| `reap_interval_seconds` | 60 | How often the daemon's reaper removes managed transient snapshots whose lease is free (also at start and after every request). |
| `worktree_reap_interval_seconds` | absent (no longer written by `init`) | Read by nothing since worktree mode was retired; still accepted because earlier releases' `init` wrote it into every existing config and config keys are strict. |
| `sweep_timeout_seconds` | 60 | Bounds one sweep: past it the sweep stops removing, releases the maintenance lock and exits 75 with `left=N`. |
| `readonly_plugin_timeout_seconds` | 10 (0 or absent means 10) | Bounds each plugin call of `status`, `list` and `ps` (`plugin unresponsive: <op> timed out after N s`); raise it for a store whose Walk takes longer. |
| `restore_timeout_seconds` | 1800 | Bounds one project's restore (its seed) after a store loss; past it the restore is killed and retried by the next maintenance round. |
| `max_attempts` | absent (never written by `init`) | Accepted and ignored: the key of the retired landing's rebuild bound, kept only so a config written by the previous release still loads; nothing reads it. |
| `module_pin_retention_seconds` | 604800 (7 days) | Keeps a submodule commit pinned in a mirror this long after it was last received, even when the published tip no longer uses it. |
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


Exit status: 0 ok, 1 failure, 2 usage/config, 75 refused for now (paused, low space, lock timeout); a failing build keeps its own status. Logs go to stderr (text) and, with `log_file`, to a size-rotated JSON audit log; every record carries `component`, `op`, `request` (the daemon's one id for the client request; all its processes share it), `invocation`, `pid`, and snapshot or build names where relevant.

## System service (`daemon`)

The pipeline runs as its own system user (`overlayfs-pipeline`, unit `overlayfs-pipeline.service`, like dockerd). Clients are the members of its group: the CLI without `-config`/`$BUILD_SNAPSHOTTER_CONFIG` sends `up down ps config logs explain project status list head sweep folder` to `$BUILD_SNAPSHOTTER_CONTROL` (`up --source` and `folder -op create -base` first prepare their object and submodule packs completely in unlinked temporary files, so the daemon's idle deadline measures only the transfer) (default `/run/overlayfs-pipeline/control.sock`, 0660). A request is one line `{"argv": [...]}` (at most 64 KiB and 5 descriptors in total, the control buffer is exactly that size and a truncated control message is refused (its descriptors are closed), within `request_timeout_seconds`; replies are written within the same deadline) with the client's stdin, stdout, stderr (and for `up` and `folder` the packs they send) passed by SCM_RIGHTS. Every request is a typed operation checked field by field (`daemon.go` `requestSchemas`): allowed flags with value patterns, required flags, the allowed descriptor counts, and positionals (`sweep`: plan only). Everything else is refused with exit 2; the rest is for operators: `sudo -u overlayfs-pipeline build-snapshotter CMD -config /var/lib/overlayfs-pipeline/config.json ...` (`serve init run pin restore remove archive pause resume generation handover`, `down -purge`, `sweep -apply`/`-everything`). The daemon runs `build-snapshotter request-supervisor CLEANUP EXTRA build-snapshotter ARGV[0] -config C ARGV[1:]` as itself; the supervisor runs itself again as the init of a new PID namespace (in a user namespace mapping the service's uid and gid to themselves; parent-death SIGKILL from the outer supervisor), and that init starts the command, so when the command ends, or either supervisor is killed, the kernel ends every process of the request, setsid'd, daemonized or fast-forking ones too. The daemon's reaper removes every managed transient snapshot (build-, ckpt-, arch-, rest-) whose lease is free: at start, after every request (triggered, never awaited by the handler; pending triggers coalesce into one run) and every `reap_interval_seconds`. Measured: one run over 3000 snapshots takes 16-21 ms. On a client hang-up (SIGTERM from the daemon) the command gets SIGTERM (the existing cancellation chain: run and pin remove their active snapshot) and SIGKILL after `cleanup_timeout_seconds`; its status is relayed as `{"exit": N}`. At most `max_clients` connections are served (more get exit 75 "busy"); a stop closes every connection; accept errors (EMFILE) back off instead of stopping the daemon. The audit log records peer uid, pid and cmdline of every request (`client request started`; the cmdline redacted like argv, in full only in the argv file).

**No operator authentication, by design.** Owner and agents run under one uid, so nothing the engine could check (group membership, process ancestry, a second credential file, out-of-band confirmation) separates them: every candidate is bypassable by the same uid. With one uid a malicious agent can do anything the owner can. The engine's job is therefore to make mistakes harmless, not to tell who made them: `up` is idempotent, `down` deletes nothing, destructive actions are bounded by R3 alone, and every request is audited with pid, uid and cmdline.

Kernel permissions, not conventions: the store (`/dev/shm/overlayfs-pipeline`, 0700), the private state and plugin socket (`/var/lib/overlayfs-pipeline/private`, 0700), the audit log and request transcripts (`/var/lib/overlayfs-pipeline/log`, 0750, files 0640: the group reads them; `status` prints `audit_log`) and the canonical repositories (`/var/lib/overlayfs-pipeline/projects/<p>.git`, group-readable, `core.sharedRepository=0640`, holding the project's locks) belong to the service; `/var/lib/overlayfs-pipeline` is `root:overlayfs-pipeline 0750` and the config (`/var/lib/overlayfs-pipeline/config.json`) `root:overlayfs-pipeline 0640`, so the service can neither change nor rename over it; `projects/` is the service's (`up` stores `<p>.json` and creates `<p>.git` there). A build path is an empty 0700 mount point: trees live only in snapshots. A build command (project code, running as the service) cannot reach the store either: the mount worker covers `root`, `state`, the plugin socket's directory, the audit log's directory and the daemon's control socket directory with an empty read-only tmpfs after mounting the snapshot, binds `projects` read-only, mounts a `/proc` of the build's PID namespace, and runs the build in a further user and mount namespace, so those mounts are locked (umount, `umount -l`, `mount --move` and a read-write remount fail) and `/proc/PID/{root,cwd,fd}` of service processes are out of reach. The service has its own usrquota on /dev/shm, which admission reads. Clients read the canonical repository with `-c safe.directory=<repo>` (git refuses another user's repository otherwise; measured).

Project file `overlayfs-pipeline.yml` (in the project's repository; strict: unknown keys are errors):

```yaml
version: 1
project: example                    # [a-z0-9][a-z0-9-]{0,63}
path: /dev/shm/example/workspace     # absolute, below a configured project_paths prefix
restart: unless-stopped             # optional: unless-stopped (default) | no (R7 restart policy)
folder:                             # optional; agent folders (folder.go)
  lease_idle_seconds: 300           # optional: a folder lease not renewed that long is free (default 300; 0: only when its holder exits)
```

A key not listed above is an error: a workspace container takes its network and `/tmp` from its native bubblewrap options.

**Project hooks.** Git invokes the repository's native `pre-commit` hook on `git commit`; the service does not invoke it.

**Submodules.** `up --source` sends the objects for the source commit and its submodules, including nested ones. The service stores submodule objects in bare mirrors under `projects/<p>.modules/` and materializes the tree from those mirrors, without fetching from URLs in `.gitmodules`.

Client streams (the main pack, submodule packs) are read completely into an anonymous file under `projects/.incoming` before any lock is taken, with an idle deadline of `request_timeout_seconds` (exit 75), at most 16 GiB and 4096 submodule entries. Mirrors change only under `locks/project-<p>.modules.lock` (taken after a project's up lock, if held, and released before the maintenance and state locks; `down -purge` takes it). Pins the published tip uses are kept whatever their age. Other pins are dropped by `sweep -apply` after `module_pin_retention_seconds` (init default 7 days) since their last receipt (recorded in `<mirror>/pipeline-pins.json`), then the mirror is pruned (`git gc --prune=now`); a sweep skips a project whose modules lock is busy.

**Claims.** `up` checks the workspace path against other projects' claims (and against the worktree root and mountpoint pattern a claim recorded by the retired worktree mode still names: the legacy worktrees there wait for `folder adopt-worktree`), under `locks/projects.lock`. Claims are recorded in `projects/<p>.claim`; `down -purge` removes the project's claim.

**What a workspace command sees.** The container's native bubblewrap options set the filesystem and network view ([Workspace containers](#workspace-containers-deployworkspacepy)). The service's source-materialization job is separate and does not execute project builds.

The imported source ref is `refs/heads/published` in the service's `<p>.git`; it is not a remote publication target. The service names source snapshots `<p>.<epoch>.git-<oid>`. The project record `<p>.json` stores the accepted file, epoch and down flag. `up` and `down` are serialized by `locks/project-<p>.up.lock`. `up` prepares the mount path without following symlinks and holds the snapshot's lease until it records the epoch.

The daemon ignores SIGHUP (logged; a terminal or session that goes away does not stop it), logs the signal that stops it, and logs `daemon stopped` or the error on every return. Provisioning (`deploy/`): `install.sh --activate /opt/overlayfs-pipeline`, `provision.sh -q KIB -c CLIENT -w PATH_PREFIX [-L WORKTREE_LAYERS]` (user, group, dirs, config with `project_paths`, quota, unit; idempotent; `-n NAME` for a disposable copy); projects are created by clients with `up --source`. Config-less clients find the daemon at `$BUILD_SNAPSHOTTER_CONTROL`, default `/run/overlayfs-pipeline/control.sock`; clients of an instance provisioned with `-n NAME` set `BUILD_SNAPSHOTTER_CONTROL=/run/NAME/control.sock` (provision.sh says so). Group membership reaches a client's processes only in a new login session (or through `sudo -u USER`). What a client does with its stdout and stderr (reads, closes, lets them fill) changes no outcome and no exit status, and no lock waits for it: Go commands buffer their stdout and print it when the process ends (after every lock is released), ignore SIGPIPE so a closed descriptor returns EPIPE instead of killing them, and send the source checkout's output (`up`) through a 65536-write queue that never blocks. When a client cannot keep up and lines are dropped, the count follows, and then again the lines that decide or explain the outcome (`level=ERROR` records and truncated lines, the last 64). A process waits at most 10 s for a client that does not read before it exits without the rest. The audit log handler is synchronous: a stalled audit filesystem stalls every process logging under a lock (not changed). No Go code writes a client's stderr synchronously: log lines go to the audit log at once and to stderr through a 256-line queue written by its own goroutine; a full queue (a client that does not read) drops lines and the process reports how many when it ends, holding no lock. Sweeps are bounded: `sweep_timeout_seconds` (init default 60) ends a sweep's context, its snapshotter RPCs and the git subprocesses that derive project generations included (not bounded: local filesystem calls on record, lock and lease files); the names a sweep reports are printed after it releases the lock, and a sweep stopped at its bound still records the maintenance stamp; it stops removing, logs `sweep stopped at its bound`, releases the maintenance lock and exits 75 with `left=N` eligible snapshots for the next sweep. The trade-off: while a sweep runs, every build's Prepare/Commit and epoch activation waits for the maintenance lock (builds up to `lock_timeout_seconds`, then 75; an `up` that already seeded up to `publication_wait_seconds`), so the bound limits that stall at the cost of reclaiming less per sweep. Measured: a sweep removing 3000 snapshots takes 16 s; a no-op `up` takes no lock at all. Every daemon config key, its default and its effect: "Settings reference" below. Test hooks exist only in the test build (`go build -tags testhooks`; `-version` prints `testhooks=on`); a release has none, and its daemon strip every `*_TEST_*` variable from what they run. Test pause points: `BUILD_SNAPSHOTTER_TEST_PAUSE=NAME:DIR` (`contended-<what>`: the first time a bounded lock wait finds the lock held; `modules-locked`: inside the mirrors' critical section, first request only (the one that creates `NAME.reached` waits, others pass); `up-seeded`, `up-purging`, `purge-finishing`, `claim-checked`, `sweep-roots-read`, `sweep-planned`, `sweep-removing`, `folder-create-journaled`), `BUILD_SNAPSHOTTER_TEST_QUEUE=N` (client output queue depth) creates `DIR/NAME.reached` and waits for `DIR/NAME.release`. Tests reach the window between the server's Prepare and its reply with `BUILD_SNAPSHOTTER_TEST_FAULT=after-prepare` (a successful Prepare is reported as failed; the build must still remove its active snapshot) and, for `serve`, `slow-prepare` (the server holds Prepare for `BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS`, default 1). Prepare runs on a context the build's cancellation does not cut (bounded by `lock_timeout_seconds`), because containerd creates the snapshot even for a client that gave up. The build command does not inherit the lease file (the mount worker, its PID namespace's init, holds it).

## Lifecycle rules the code enforces

- Reclaiming storage goes only through `sweep` (records, then directories without a record) or `remove`; never `rm` in the backend or the state directory. Guards against a cleanup that deleted service files: `serve` refuses a backend whose `metadata.db` is gone. What a sweep protects is head, config `protect`, given roots, held leases and every project's generation, derived from its canonical repository at sweep time, so no protection record can go stale.

- Leases: every build (`build-<id>`) and every checkpoint/archive/restore transient (`ckpt-`, `arch-`, `rest-`) holds a flock in `state/leases`, inherited by the namespace. A record whose lease is free is abandoned and sweepable; a SIGKILLed client is reclaimed by the next sweep.
- Maintenance lock (`state/locks/maintenance.lock`): sweep and remove hold it exclusively; builds hold it shared only around name resolution + Prepare and around Commit. A sweep never waits for a running build. Waits are bounded by `lock_timeout_seconds`; the refusal names the holder pids.
- Admission: every `maintenance_every`-th build sweeps; low space forces a sweep at most once per `maintenance_min_interval_seconds`; a failing sweep is logged and does not block; insufficient space afterwards refuses with exit 75 naming the failing check. A build's own `-generation` parent is protected from the sweep its admission runs. Other non-root bases are collectable: protect long-lived ones with `-protect` or config `protect`.
- Head: `state/head` names one committed snapshot; only `restore -head` moves it, by compare-and-swap under `state/publish.lock` (`publishHead`). Leftovers of a previous release under `state/locks/` are neither read nor written; `projects/<p>.live`, which nothing writes now, is removed only by `down -purge` with the project.
- Lease acquisition verifies the locked inode and retries at most 6 times with exponential backoff when a concurrent sweep prunes the file.
- Checkpoint: at `checkpoint_depth` layers the merged view is copied once into `flat-<parent>` (per-parent lock), after checking space for the chain's stored usage.
- OverlayFS in a user namespace leaves `work/work` with mode 000; `serve` restores owner access before Remove/Cleanup, which otherwise left backend directories without records.

## Migrating an installation of an older binary (not tested live)

Worktree mode is retired: a project file with a `worktree:` section is refused (an unknown key). A worktree an older release created moves into an agent folder with `build-snapshotter folder adopt-worktree --project P PATH`, run as its owner; the old upper is parked under `<uppers>/.adopted/<name>` with a marker recording what was parked and where.

Before switching a deployment that used `landing:`, stop dispatch and let existing requests finish. Update each project file to use top-level `path:` and remove the entire `landing:` section. The workspace service rejects the old schema; the project's native Git commit hooks are configured separately. Preserve existing repositories and workspace state before switching; review `sweep` in plan mode before applying any cleanup.

## Deploying

A service runs a release, never this working tree: `./install.sh [--activate] PREFIX` builds `git archive HEAD` into the immutable `PREFIX/releases/<commit12>/` (`build-snapshotter`, `workspace` (the same binary under that name), `folder_rechain.py`, `folder_safepath.py`, `SHA256SUMS`, and the fork as `bin/fuse-overlayfs` with `bin/SHA256SUMS`; install.sh's header lists them); when PREFIX is not writable everything after `git archive` happens as root in a 0700 stage through `/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin` (sudo on this host keeps the caller's PATH; every deployment script calls root this way), root's own module cache `PREFIX/.gomodcache` (downloaded and verified against go.sum and the checksum database; needs network) and build cache `PREFIX/.gocache`. SHA256SUMS is written by the build step itself: it detects changes made after the install, nothing earlier. `--activate` verifies the release against its SHA256SUMS, then renames the symlink `PREFIX/current` to it; the unit checks `PREFIX/current` against its SHA256SUMS in `ExecStartPre` (a modified release does not start) and execs `PREFIX/current/build-snapshotter`. `build-snapshotter -version` prints `commit= built= state_format= testhooks=`; `status` prints `release`, `daemon_pid`, `daemon_release`, `daemon_started`, `daemon_uptime_seconds` (from `<state>/daemon.json`, written at the daemon's start) and `state_format_version`; a state whose `<state>/format_version` is not this release's format is refused by every command. Upgrading is `install.sh --activate PREFIX`: after the symlink it runs `build-snapshotter handover PREFIX`, which sends SIGUSR2 to the serving daemon (named by `CONTROL.pid`) of every pipeline running `PREFIX/current/build-snapshotter` (`systemctl reload` runs the same command; if the pid file names a daemon that has handed over already, the request follows its record to the successor). That daemon first verifies the target release against its SHA256SUMS and checks that it has `handover` (otherwise it refuses: a release from before handover, e.g. a rollback to one, needs a restart), then starts the release `PREFIX/current` names now and passes it the listening control and plugin sockets and their locks by descriptor; the new daemon reports `MAINPID=`/`READY=1` to systemd (`NotifyAccess=all`; the unit stays `Type=simple` with an `ExecStartPost` that waits up to 60 s for the control socket, so a release from before handover still starts under it) and accepts; the old one stops accepting, finishes every request in flight, stops its plugin server gracefully and exits 0. The new daemon's plugin server opens the metadata store when the old one has closed it. Nothing is cut and clients connecting meanwhile are served by the new daemon. The outcome is printed per daemon (`handover CONTROL: pid OLD finishes its N requests in flight, then exits; pid NEW (EXE) serving`) and recorded in `CONTROL.handover`; a new daemon that exits before accepting (or does not accept within 120 s) is killed and the old one keeps serving (exit 1); a successor running another release than `PREFIX/current` names when the command ends is reported as a failure. `KillMode=control-group`: a stop during a drain sends SIGTERM to both daemons, so both terminate their requests with cleanup. A daemon from before socket handover writes no `CONTROL.pid` and is not signalled (`handover` and `systemctl reload` fail naming this): it needs one `systemctl restart`, which, like stop, terminates requests in flight. Systemd socket activation was not used: systemd stops a service before starting it again, so the new release would wait for the slowest request in flight. Every activation records the release it replaces as the symlink `PREFIX/previous`. Rolling back needs no source tree: `./install.sh --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX` re-points `current` to RELEASE (a `<commit12>` under `PREFIX/releases`; default the one `previous` names) and `previous` to the release left, then restarts the unit (default `overlayfs-pipeline`; `none` leaves it to the operator). The rollback restarts the unit rather than handing over (a target may predate handover), so it cuts requests in flight. Refused, with `current` unchanged: an unknown release, one that fails its SHA256SUMS, one from before `check-state`, and one whose `build-snapshotter check-state -config FILE` (default `/var/lib/<unit>/config.json`) does not accept the state on disk; a missing state directory is refused, not read as format 0. When PREFIX needs root, `--config` and `--unit none` are refused and check-state runs as the unit's user; check-state only reads (no audit log, no lock). A failed restart switches `current` and `previous` back. `from` is what `current` pointed at when it was switched. check-state accepts the state format `STATE/format_version` of its own release or older (the daemon migrates older at its start) and refuses newer. It prints `from -> to` and the next step (check the service; undo with `--rollback FROM`).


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

## Folder leases

A sandbox that works in a folder holds it through a lease that the service records in the folder's record (design S5, folder_lease.go).

- `folder lease ID [--pid PID] [--label L] [--json]` records the holder: pid, its start time from `/proc/<pid>/stat`, uid, label. The default `--pid` is the client's parent. The pid must exist and belong to the caller (the operator may name any). A live lease of another holder is refused, naming the holder; the same holder (same pid and start time) renews it.
- `folder unlease ID [--pid PID]` drops the lease. While the lease is live, only its holder or the operator may drop it.
- `folder release ID` refuses while a live lease exists and names the holder.
- The folder pass does not reap a leased folder: its entry says `kept: leased by ...`, and an audit line records it.
- `folder ls` shows the holder (`leased pid ... (not reaped, not released)`, or `lease free: <why>`). `folder ls --json` has `lease: {pid, start, uid, label, at, renewed, idle_seconds, live, expired}`.
- A lease is free, and treated as absent, when its holder pid is gone, when the pid was reused (different start time), or when it was not renewed within `folder.lease_idle_seconds` (default 300; 0: no time expiry).
- Client requests run in their own PID namespace with their own `/proc`, so the daemon reads the processes a `folder` request may ask about (its `-pid` and every recorded holder) in the host's namespace and passes them in `BUILD_SNAPSHOTTER_HOST_PROCS`. A holder in a PID namespace the daemon does not share is refused as not existing.

## Workspace containers (`workspace`)

```
workspace volume create NAME DIRECTORY
workspace up -f FILE --name NAME
workspace down NAME
workspace ps
```

- **One command.** The engine binary, invoked under the name `workspace` (`cmd/workspace/workspace_command.go`), serves `volume create`, `cache create NAME SOCKET`, `cache rm NAME`, `up`, `down`, `ps` and the hidden `bridge` the unit runs; `install.sh` installs the same binary under that name, and `main.go` dispatches on it.
- **Volume.** A project of the service. `volume create` writes `version: 1, project: NAME, path: <root>/NAME` (root: `--volume-root` or `$WORKSPACE_VOLUME_ROOT`, under `project_paths`) and runs `up -f FILE --source DIRECTORY`; the service checks HEAD out into its source snapshot. No project code runs.
- **Container file.** Native bubblewrap YAML plus `volumes: [{name, target}]` and `caches: [{name, target}]`. It is read with a BaseLoader's rules (scalars stay their text, order kept; anchors, aliases, tags and duplicate keys refused); the two extra keys are removed and the remainder is validated by `bwrap --check FILE` before anything is reserved, then run by the `bwrap` binary (bubblewrap with `--check`, b1-config-check 4e6a68f or later). Targets are canonical absolute paths, not `/`, not overlapping between volumes and caches. A `command` is required.
- **Attachments.** One folder per caller uid, container and volume: id `w` + the first 20 hex of sha256(uid, container, volume). Owned by the caller (the daemon's owner check); kept by `down`; reattached by the next `up` of the same name. Two containers never share a writable layer. The folder's mount is bound at the target after the native options.
- **Lifecycle.** `up` validates the native configuration with `bwrap --check`, takes `NAME.lock`, refuses while the unit runs, writes the record (`$XDG_STATE_HOME/overlayfs-pipeline/workspaces/NAME.json`), creates missing folders, starts `overlayfs-workspace-NAME.service` in the caller's systemd user manager (`systemd-run --user`, Type=exec), leases every folder on the unit's main pid, then releases the bridge (`workspace bridge`), which renews the leases, checks it holds them, binds and spawns, and reports ready. Any failure before that: the unit is stopped and waited for, the leases dropped, the folders this attempt created released, the record restored. The bridge gives up when `up` dies before releasing it. `down` stops the unit, waits until it is inactive, then drops any lease left. A sandbox that exits by itself ends the unit; the bridge unleases.
- **Credentials.** Everything in the container file runs as the caller; nothing of it runs as the service user.
- **Not available inside a container:** git on the volume (the folder's `.git` names the service's repository, which is not bound), the agent channel (`/run/agent.sock`, `bs agent sync`), `/git-store`, and the launcher's fixed seccomp filter and forbidden-bind check (the native options decide).

Tests: `tests/workspace_acceptance.py`, and the Go tests in `cmd/workspace` with the recorded formats in `cmd/workspace/testdata`. The folder suites keep a test-only launcher, `tests/agent_sandbox.py`, for the agent channel, repository protections and leases (`tests/agent_sandbox_acceptance.py`, `tests/agent_sandbox_mutants.py`).
