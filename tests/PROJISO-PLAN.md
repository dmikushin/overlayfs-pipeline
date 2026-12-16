# Project build isolation port plan (PROJISO)

Reference: Go `internal/engine/isolation.go`, `internal/engine/forkmount.go`, and
`internal/engine/main.go:938-1190`, at base `eb29f761`. Ruling R23
(`swarm/RULINGS.md:74-77`) keeps `run` refusing when `OVERLAY_LAND_PROJECT` is
set, with "project build isolation is not ported", because the operator payload
would weaken a project build. That refusal is removed only when the pieces
below have landed; until then `cpp/tests/run_go_parity_test.cpp:424`
(`RunGoParity.RefusesProjectBuildIsolationUntilProjectPathSlice`) pins it.

C++ status is taken from `cpp/core/mount_worker.cpp`,
`cpp/core/commands.cpp`, and `cpp/core/isolation*` (no such files exist:
`cpp/core/isolation*` matches nothing; the mount worker's isolation code lives
in `cpp/core/mount_worker.cpp:168-390`).

The recorded tests use two existing Go-as-reference harnesses:

- Payload composition: `cpp/tests/isolation_go_values_test.cpp:16`
  (`Isolation.ConfigCasesMatchGoGolden`) compares
  `ws::commands::run_isolation_json` with rows in
  `cpp/tests/goldens/isolation_go.json`, which `TestIsolationGoRecorder`
  (`cpp/tests/isolation_go_recorder_test.go:25`) rewrites from Go's
  `Config.isolation()` through `cpp/tests/run/record.sh:10-12`
  (`go test -tags recorder -overlay cpp/tests/run/record-overlay.json`).
- Mount worker: `cpp/tests/mount_worker_test.cpp:96-111` (`namespaced_worker`)
  runs a binary's `mount-worker TARGET MOUNTS ISOLATION COMMAND...` in a new
  user, mount and PID namespace via `/usr/bin/unshare -U -m -p --fork`
  (with `--map-root-user`), and compares the Go and C++ worker's exit status and
  single slog record (`MountWorker.IsolationStepErrorsMatchGo`,
  `mount_worker_test.cpp:140-172`). Project-path tests use the same harness
  with `setsid unshare -Ur -m -p --fork` and the same payload for both binaries;
  the worker is detached in its own session so the namespace and its mounts
  go when the namespace init exits.

## Items

### 1. Claims reading into the isolation payload (`Config.isolation`)

Go: `internal/engine/isolation.go:82-165`.

- env selection `OVERLAY_LAND_PROJECT`: `isolation.go:97` (set for the build
  child at `project.go:662`, `overlay_base.go:631`);
- `Forbidden` pipeline dirs: `isolation.go:102` with `pipelineDirs`
  `project.go:1189-1197`;
- claim glob and read: `isolation.go:103-120` (`*.claim`, JSON array of
  directories, `legacyWorktreeClaimPrefix = "worktree:"` at
  `git_source.go:774` dropped at `isolation.go:111`; other projects'
  directories forbidden when `name != current` `112-114`; added to `ro` only
  when `current == ""` `115-117`);
- project branch: `MinimalRoot = true` `129`, `Network = false` `132`,
  `Exposes` view writable `134`, `OVERLAY_LAND_PATH` writable single `134`,
  `OVERLAY_LAND_REPO` / `OVERLAY_LAND_MODULES` `138-142`,
  `OVERLAY_LAND_TAR` directory `145-147`;
- expose absolute filter `149`, cover sort/dedup/nesting `153-163`;
- payload struct and JSON names `isolation.go:20-49`, `cover` `65-72`.

C++ status: `cpp/core/commands.cpp:3601-3677`
(`run_isolation_json_impl`) is operator-only. It already reads `*.claim`
(`3629-3658`) and drops `worktree:` entries (`3653`), but it appends every
claim directory to both `forbidden` and `ro` (`3654-3655`) regardless of
`OVERLAY_LAND_PROJECT`, never reads `OVERLAY_LAND_PROJECT`/`_PATH`/`_REPO`/
`_MODULES`/`_TAR`, and hardcodes `exposes: null`, `network: true`,
`minimal_root: false` (`3672-3675`). `cmd_run` refuses any non-empty
`OVERLAY_LAND_PROJECT` at `commands.cpp:3909-3914`. `cpp/core/mount_worker.cpp`
has no `forbidden` member in `Isolation` (`174-179`) and `parse_isolation`
(`240-276`) ignores the field; no `cpp/core/isolation*` exists.

Go-recorded test: extend `cpp/tests/goldens/isolation_go.json` with rows that
set the five `OVERLAY_LAND_*` variables and create claim files for the current
project, another project, and a legacy `worktree:` entry; the recorder
(`cpp/tests/isolation_go_recorder_test.go:25`) needs per-case env and claim
fixtures, and `Isolation.ConfigCasesMatchGoGolden`
(`isolation_go_values_test.cpp:16`) compares the whole JSON payload (its
`checked == 8` count at line 46 is updated). Cases: operator (`current==""`)
with claims; project with own + other + legacy claims; project with empty
repo/modules; project with `OVERLAY_LAND_TAR`; project with relative
`OVERLAY_LAND_PATH` (dropped by `149`).

### 2. Minimal root construction

Go: `internal/engine/isolation.go:324-566` (`pivot`): sources opened O_PATH
before the root exists `340-354`; `systemDirs` `60`, `355-359`; exposes via
`openNoSymlinks` `360-369`; devices `63`, `370-378`; new root tmpfs on `/tmp`
`429-432`; private `/tmp` 1777, `/run` 0755, `/dev/shm` 1777 `436-443`;
bind loop `444-490` (symlink recreation `449-453`, file touch for devices
`455-458`, mkdir `459-461`, `MS_BIND|MS_REC` or `MS_BIND` for `Single`
`464-468`, `Single` EINVAL fallback `469-477`, read-only remount `481-489`);
fork binary/layers binds `491-512` (item 7); devpts + `/dev/{ptmx,fd,stdin,
stdout,stderr}` `513-522`; `/proc` mount `523-528`; worker binary bind
`529-545` (item 6); `pivot_root` `546-565` (item 3); root remount read-only
`560-565`.

C++ status: `cpp/core/mount_worker.cpp:347-353` refuses `minimal_root` with
`"project build isolation is not ported"` before any step of `pivot`; there is
no `systemDirs`, devices, `openNoSymlinks`, `coverSubmounts` (Go
`isolation.go:169-193`), or minimal-root code in `mount_worker.cpp` or
`commands.cpp`, and no `cpp/core/isolation*`.

Go-recorded test: `MountWorker.ProjectMinimalRootMatchesGo` runs Go and C++
`mount-worker` under `setsid unshare -Ur -m -p --fork` with the same payload
(`minimal_root:true, network:false`, one project expose) and a command that
prints `pwd`, sorted `ls -1a /`, modes of `/tmp` `/run` `/dev/shm`,
`/dev/null` read, symlink targets of `/bin` and `/dev/fd`, `/.overlayfs-pipeline`,
and whether `touch /root-file` fails; exit code, slog record and normalised
stdout must match.

### 3. pivot_root and old-root detachment

Go: `internal/engine/isolation.go:546-559`: `MkdirAll(at("/.oldroot"), 0700)`
`547-549`, `unix.PivotRoot(newRoot, at("/.oldroot"))` `550-552`, `Chdir("/")`
`553-555`, `Unmount("/.oldroot", MNT_DETACH)` `556-558`, `Remove` `559`; root
remount read-only with locked-flag repeat `560-565`.

C++ status: no `pivot_root`, `PivotRoot`, `MNT_DETACH`, `/.oldroot` or root
remount in `cpp/core/mount_worker.cpp` (grep for `PivotRoot|pivot_root` in
`cpp/core` matches only a comment in `cpp/core/overlay_seed.cpp:7`); no
`cpp/core/isolation*`.

Go-recorded test: `MountWorker.ProjectPivotMatchesGo` under the same namespace
harness; command prints `/proc/self/mountinfo` (sorted, normalised) and checks
`test ! -e /.oldroot`, `! grep -q <fixture-host-path> /proc/self/mountinfo`,
write to `/` refused with EROFS, and `cd /` works; Go and C++ must match.

### 4. The binds a minimal root makes

Go: `internal/engine/isolation.go:340-378` (sources and `Single`/`Writable`
semantics), `444-490` (bind from `/proc/self/fd/N`, single bind, EINVAL
fallback with `coverSubmounts` `169-193`, read-only remount `481-489`),
`60` (`systemDirs`), `63` (`devices`), `openNoSymlinks` `571-577`, `single` tag
`isolation.go:71`.

C++ status: operator covers/binds only: `cpp/core/mount_worker.cpp:314-324`
(`bind_source`, always `MS_BIND|MS_REC`), `354-388` (`apply_isolation`), and
`cpp/core/commands.cpp:3604-3609` (`cover_json` emits `single`). No
`/proc/self/fd` bind into a new root, no `Single` EINVAL fallback, no
`coverSubmounts`, no system-directory or device binds.

Go-recorded test: `MountWorker.ProjectBindsMatchGo` with a payload exposing one
writable view, one `Single` writable path with a pre-existing bind mount
inside it, and one read-only directory; command writes into the writable
exposes (fixture checks the host side sees the file), tries writing the
read-only expose (fails), lists the `Single` child mount point (absent, from
`coverSubmounts` or the single bind), and reads `/usr` `/etc` `/proc` `/dev`.
Go and C++ outputs and host-side effects must match.

### 5. Resolver files

Go: `internal/engine/isolation.go:309-318` (`resolverDirs` always returns
`/run/systemd/resolve`; target argument ignored) and `379-398` (only when
`iso.Network`; reads `/etc/resolv.conf` link, opens with `openNoSymlinks`,
ENOENT skipped, mounts source `/run/systemd/resolve` read-only into the root).

C++ status: `cpp/core/mount_worker.cpp` has no `resolverDirs`,
`/run/systemd/resolve` or `/etc/resolv.conf` handling; `commands.cpp` hardcodes
`network: true` (`3673`) but never contributes resolver sources; no
`cpp/core/isolation*`.

Go-recorded test: `MountWorker.ProjectResolverMatchesGo` with a
`minimal_root:true, network:true` payload and a fixture `/etc/resolv.conf`
target; command prints `readlink /etc/resolv.conf` and `ls -1a
/run/systemd/resolve` (or absence when the host has none) and a failed write
there; Go and C++ must match on the same host. A `network:false` payload has no
host `/run` entries (asserted in the same test).

### 6. Worker-binary bind and post-pivot re-exec

Go: `isolation.go:195-198` (`workerBinary =
"/.overlayfs-pipeline/workspaced"`), `pivot` `529-545` (mkdir, touch 0555,
bind `/proc/self/exe` at `workerBinary`, remount read-only nosuid/nodev);
`main.go:1043-1074` (`leaveOldNamespace`), `1098-1121` (`nsenter --mount=
/proc/<child>/ns/mnt -- /.overlayfs-pipeline/workspaced mount-worker-wait
<child> <gate-fd>`), `1123-1125` (`nsenterPath` `/usr/bin/nsenter`),
`1127-1190` (`mountWorkerWait`), `1077-1096` (`buildExecGate`).

C++ status: no `workerBinary` bind or `nsenter`/`mount-worker-wait` dispatch
in `cpp/core/mount_worker.cpp` or `cpp/control_main.cpp` (grep for
`mount-worker-wait|nsenter` in `cpp/core` matches only the usage text at
`cpp/core/commands.cpp:1907`); `build-exec-gate` is already ported at
`cpp/core/build_exec_gate.cpp:49-84` and dispatched at
`cpp/control_main.cpp:226-228`. Parent `run` lacks the gated start and
`leaveOldNamespace` (`commands.cpp:3915-3921` calls `run_mount_worker`
directly).

Go-recorded test: `MountWorker.ProjectWorkerBinaryMatchesGo` under the namespace
harness with a `minimal_root:true` payload; command checks
`/.overlayfs-pipeline/workspaced` exists, is mode 0555, is not writable, and
`sha256sum` equals the worker binary's; then a `RunGoParity` test (same shape as
`IsolationViewMatchesGo`, `run_go_parity_test.cpp:455`) runs a project build on
both binaries and compares output plus the absence of the worker in the host
namespace after exit (Go's `mount-worker-wait` gate).

### 7. Fork layers and the post-pivot fork helper

Go: `isolation.go:39-48` (`ForkDevice`/`ForkLayers`/`ForkBinary`, all `json:"-"`),
`53-56` (`forkLayerDir = "/.overlayfs-pipeline/layers"`, `forkBinaryPath =
"/.overlayfs-pipeline/fuse-overlayfs"`), `pivot` `370-378` (`/dev/fuse` added
when `ForkDevice`), `399-419` (open layers and fork binary), `491-512` (bind
fork binary at `forkBinaryPath`, layers at `forkLayerDir/<index>`);
`main.go:978-1005` (deferred `openForkFiles` when `minimal_root`),
`1009-1013` (`deferred.mount(path)`); `forkmount.go:113-151` (`openForkFiles`:
upper and workdir bound by common parent to avoid EXDEV), `158-189`
(`mount`: make target `MS_SHARED`, run `workerBinary fork-mount-helper` with
`CLONE_NEWNS|Setsid`, `killPoint("vfolder-mounted")`, `MS_PRIVATE`, detach
`/dev/fuse`, `forkBinaryPath`, layer binds, `statfs` FUSE check),
`194-200` (`forkMountHelper` execs `forkBinaryPath` as `fuse-overlayfs`).

C++ status: `cpp/core/mount_worker.cpp:174-179` has no fork fields; `worker`
`434-453` runs a `fuse-overlayfs-fork` mount inline in the first namespace
(`fork` + `setsid` + `chdir /` + `execl`), with no `forkLayerDir`/
`forkBinaryPath`, no `fork-mount-helper`, no deferred `openForkFiles`, no
`MS_SHARED`/`MS_PRIVATE` dance and no detach/statfs check; `parse_isolation`
`240-276` has no `fork*` keys (Go never serialises them anyway);
`commands.cpp:3679-3699` (`run_fork_mounts`) only rewrites overlay options to
`verify_cost`. Grep for `fork-mount-helper` in `cpp/core` matches only usage
text at `commands.cpp:1907`. No `cpp/core/isolation*`.

Go-recorded test: `MountWorker.ProjectForkHelperMatchesGo` under the namespace
harness with a `minimal_root:true` payload and a `fuse-overlayfs-fork` mount
(lower/upper/work fixtures, `WS_FUSE_BIN` as source, `verify_cost`); the command
reads a lower file, writes a file, prints `stat -f -c %T` of the build path and
`ls -1a /.overlayfs-pipeline /dev/fuse` (all absent after the helper), and the
fixture checks the upper directory. `MountWorker.ProjectForkErrorsMatchGo` adds
the refusal rows (`forkmount.go:160,166,173,181,186` and `main.go:985` two
verification folders) compared as Go's slog record, following
`IsolationStepErrorsMatchGo`.

### 8. Error texts

Go (all `fmt.Errorf` texts that `main.go:938` and `mounted` can log):

- operator/apply: `isolation.go:230` "mount worker: open %s to bind it back",
  `238` "mount worker: mount the build's /proc", `250` "mount worker: cover %s",
  `256` "mount worker: make the mount point %s", `259` "mount worker: bind %s
  back", `264` "mount worker: statfs %s", `267` "mount worker: remount %s
  read-only", `276` "mount worker: make the cover of %s read-only", `188`
  "cover %s";
- network: `isolation.go:288,292,300,304`;
- pivot: `isolation.go:350,366,394,403,411,431,441,451,475-479,487,500,510,527,
  541,544,551,557,564`, `openNoSymlinks` `574` ("runs through a symlink;
  symlinks are refused in declared paths");
- mounted/worker lifecycle: `main.go:940` "invalid mount-worker arguments",
  `945` "make mounts private", `952` "cannot contain symlinks (resolves to
  %s)", `959` "must be empty", `985` "more than one verification folder for
  %s", `1050` "nsenter (util-linux) is required to run a project build",
  `1060`/`1072` gate pipe, `1120` "exec nsenter into the build's mount
  namespace", `1083`/`1088` gate usage/close, `1154`/`1160` wait pid/gate;
- fork helper: `forkmount.go:87,160,166,173,181,186,196,199`.

C++ status: operator texts already match in `cpp/core/mount_worker.cpp:280-390`
(and are covered by `MountWorker.IsolationStepErrorsMatchGo` and
`IsolationDecodeErrorsMatchGo`); the project-path texts have no counterpart
because `apply_isolation` returns `"project build isolation is not ported"`
(`mount_worker.cpp:350-353`) and `cmd_run` returns the same at
`commands.cpp:3912-3914`; no `cpp/core/isolation*`.

Go-recorded test: extend `MountWorker.IsolationStepErrorsMatchGo`'s table with
minimal-root payloads that reach each new refusal (symlinked expose,
non-directory bind target, unwritable remount, missing layer, missing fork
binary, two fork mounts) and compare Go's and C++'s exit code and single slog
line exactly, as the existing table at `mount_worker_test.cpp:140-172` does.

## Status after `projiso4`

Landed:

- item 1 (`e251037`): `Config.isolation` claims reading and project payload
  composition in `cpp/core/commands.cpp` (`run_isolation_json_impl`), 12
  Go-recorded Config rows in `cpp/tests/goldens/isolation_go.json`.
- item 2 (`da1a180`): `apply_minimal_root` in `cpp/core/mount_worker.cpp`
  builds Go's minimal root (`pivot()` layout, sources, binds, resolver,
  devpts/proc symlinks, worker-binary bind, `pivot_root`, old-root detach,
  read-only root); 2 Go-recorded layout rows with 55 lines.
- `projiso3` (`9b8c176`): post-pivot re-exec in `cpp/core/mount_worker.cpp`
  and `cpp/control_main.cpp`: `run_project_build` starts `build-exec-gate` in
  the build's user/mount namespace on a gate pipe and execs `nsenter` into the
  child's mount namespace; `mount_worker_wait` (`mount-worker-wait`) writes
  the gate byte, forwards termination signals, reaps the build and kills the
  rest of the PID namespace. Layout rows extended with the `mount-ns same` line
  (57 lines total); 7 Go-recorded `wait` refusal rows.
- item 7 (`projiso4`): fork layers and the post-pivot fork helper:
  `open_fork_files` maps lowerdir/upperdir/workdir options to
  `/.overlayfs-pipeline/layers/<index>` (upper/work bound by common parent),
  `apply_minimal_root` binds `/dev/fuse` when `fork_device` and binds the fork
  binary and layers before `pivot_root`, `mount_fork_files` makes the target
  shared, runs `fork-mount-helper` in a copied mount namespace, emits
  `vfolder-mounted`, privatises, detaches `/dev/fuse`, the fork binary and all
  layers, and checks FUSE statfs; `fork_mount_helper` execs the bound fork.
  Go-recorded `layout-fork-helper` row (9 lines, fork probe) and Go-vs-C++
  fork folder/error/helper-refusal tests.
- item 8 (`projiso5`): Go-recorded worker-refusal table (`worker` rows in
  `cpp/tests/goldens/isolation_go.json`) covering mounted lifecycle errors
  (usage, private, missing/symlink/nonempty/file target), pivot refusals
  (symlinked/non-directory expose, missing layer/fork, too many verification
  folders), fork-helper exit/signal/statfs/usage/exec, gate usage, isolation
  decode and operator cover/expose refusals. Mismatches fixed in
  `cpp/core/mount_worker.cpp`: single slog record with Go's text for usage,
  private, lstat/open/symlink/empty target errors; helper exit status
  propagated as the worker's exit code; `mount_worker_main` returns the
  logged exit code. `Isolation.MountWorkerRefusalsMatchGoGolden` compares all
  21 rows.
- item 9 part 1 (`projiso6`): `restore-runtime` command body in
  `cpp/core/commands.cpp` and dispatch (`main.go:307,468-472`):
  `cmd_restore_runtime` locks the project up lock, loads the record, returns on
  `down`, prepares the landing path, checks the kind, re-seeds overlay
  versions through `overlay_reseed`, checks `missing_runtime`, reads the
  published line, takes the snapshot lease, builds the source command via
  `prepare_source_snapshot_command` (`cpp/core/project.cpp`, Go's
  `sourceCheckout` script, `run -config ... -commit ...` argv and
  `OVERLAY_LAND_*`/git env) and runs it in a session with SIGTERM/SIGINT
  cancellation; `restore-runtime` prints Go's error line (newlines as spaces)
  to stdout, the busy line with exit 75, failures with exit 1. Go-recorded
  `cpp/tests/goldens/restore_runtime_go.json` (`cpp/tests/restore_runtime/record_go.py`)
  has 10 rows compared by `RestoreRuntime.CommandRowsMatchGoGolden`:
  success with existing generation, down, symlink path, unknown kind, missing
  project, missing published ref, busy up lock and dispatch refusals. Note:
  Go's `restore-runtime` body writes no `state/restore/<name>.json` (the
  daemon's startRestore owns that series), only the transient
  `state/runtime/<name>.up.json` marker, landing path and snapshot lease.

Remaining:

- item 9 part 2 (`projiso7`): removed the R23 `cmd_run` refusal
  (`commands.cpp`); `run` now passes the project isolation payload (minimal
  root, fork helper, post-pivot nsenter and gate) to the mount worker.
  `RunGoParity.ProjectBuildIsolationMatchesGo` replaces the refusal test as a
  positive Go-vs-C++ parity test, and the restore-runtime missing-generation
  seed row (`success-missing-generation-seed`) records the `run -commit` seed
  snapshot (`.git`, `hello`) and lease. R23 is satisfied/superseded; the
  ruling file is left untouched by request.
- still open on other branches: wiring `prepare_source_snapshot_command` into
  the `up`/`finish_existing_up` hooks and the daemon-side restore series
  (`startRestore`/`runtimeGate`) that stays on the RUNTIMEREC branch.
