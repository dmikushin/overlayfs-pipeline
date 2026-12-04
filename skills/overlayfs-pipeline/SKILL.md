---
name: overlayfs-pipeline
description: Develop and operate the OverlayFS verification and Git publication pipeline; use for workspace lifecycle, snapshot retention, and incident recovery.
---

# OverlayFS pipeline

Read `review/overlay-review-m4.md` before changing lifecycle or publication. Separate independently reproduced defects from hypotheses and record evidence against the exact revision.

- Run builds in private mount namespaces at stable absolute paths. Reuse immutable warmed objects and keep the compiler cache outside snapshots. Do not copy the base per job or mount disk-backed project symlinks into the RAM tree.
- Verify the exact candidate before Git publication. Never mark a rejected or stale candidate as landed. Preserve active leases and their ancestry; remove unneeded snapshots through the snapshotter API, leaf first. Do not delete backend directories or active build state directly.
- Use a disposable backend, socket, and Git fixture for tests. Never aim a test at a live service.
- For lifecycle changes, reproduce the failure first. Test normal operation, interrupted builds, stale publication, low space, and recovery; verify warm objects are reused and retained storage stays bounded. Report component, operation, cause, and tested outcome. Keep an audit trail with job, snapshot, and Git identifiers.
- The coordinator owns live deployment and any changes to shared refs. Do not restart workers, migrate live storage, or push without authorization.

## Build and test

```sh
GO111MODULE=on go build -o ~/scratch/<project>/build-snapshotter .
GO111MODULE=on go test -count=1 .                                       # unit: mountinfo, dqblk, config nesting, lease retry
python3 integration_test.py ~/scratch/<project>/build-snapshotter     # 54 scenarios (compose_* cover project files; review_* are regressions of review findings), about 70 s
python3 integration_test.py BINARY --via-daemon                         # same, `daemon` instead of `serve`; client commands through the control socket
python3 integration_test.py BINARY -k land_adapter                      # one scenario
deploy/selftest-isolation.sh --negative                                 # real disposable system user (sudo): kernel-permission checks + their negative controls
deploy/negative-controls.py ~/scratch/<project>/mut [NAME...]           # one mutant per protection; its scenario must fail
```

Each scenario runs its own `serve` in a private `/dev/shm/bs-*` directory (real files, no symlinks) and removes it; `quota_reading` additionally uses a temporary directory under `$BS_DISK_TMP` (default `~/scratch`) to check a filesystem without quota accounting. `--containerd` adds the proxy-plugin check; containerd cannot start as an unprivileged user on this host, so it is skipped by default. Every safety mechanism needs a negative control: remove the mechanism and show the matching scenario fails.

## Configuration

The binary has no built-in paths. Every command reads the JSON config named by `-config` or `$BUILD_SNAPSHOTTER_CONFIG`; unknown fields and invalid values are rejected. `init` writes one (never overwrites, creates private directories, requires an empty view):

```sh
build-snapshotter init -config CFG -root BACKEND -socket RUNDIR/plugin.sock -state STATE -view VIEW \
  [-log-file LOG] [-min-free-bytes N] [-max-backend-bytes N] [-user-quota auto|required|off] \
  [-checkpoint-depth 24] [-maintenance-every 8] [-maintenance-min-interval 60] \
  [-lock-timeout 600] [-publication-wait 3600] [-publication-queue-max 32] [-speculation-depth 8] [-cleanup-timeout 30] [-log-max-bytes N] [-log-keep N] [-protect NAME]... [-required-root NAME]...
```

`root`, `state`, `view` and `projects` (optional, `-projects DIR`: canonical repositories and project settings for `daemon`) must be disjoint, and `socket` and `log_file` must lie outside all of them.

`user_quota=auto` reads the caller's quota with `quotactl_fd(2)` on the backend filesystem when its mount has a quota option (per-mount or super options), `required` always reads it; both fail closed if the read fails or is meaningless. The effective limit is the smaller non-zero of the soft and hard block limits. A reply with no limit and no accounted space is treated as meaningless, not unlimited: bcachefs without quota answers success with an all-zero dqblk (measured). `max_backend_bytes` caps the snapshotter's own usage accounting (0 disables it); it scans active uppers on every admission, measured at about 0.85 s for an active build holding 200,000 files (4 µs per file), so keep it off on hosts whose quota already bounds the backend.

## Commands

| Command | Purpose |
|---|---|
| `serve` | Upstream containerd OverlayFS snapshotter over gRPC. One server per socket (lock file); a stale socket left by a killed server is replaced. Reclaims orphaned backend directories at start. Refuses to start when `metadata.db` is missing or empty while `snapshots/` holds directories: an empty store reuses ids from 1, and the first Prepare collides with directory 1 and its failure path deletes it (measured). |
| `run [-publish \| -commit NAME] [-generation G] [-protect R]... -- cmd` | Validation (no base, missing parent, existing name: exit 1/2 without counting or sweeping), admission, then the build in a private namespace at `view`. `-publish` takes the publication reservation and compare-and-swaps `state/head`. |
| `status [-json]` | Head, pause flag, counter, last sweep, record counts, backend directories, held leases, space and quota. |
| `list [-usage]`, `head` | Inventory; published generation. |
| `sweep [-apply] [-everything] [ROOT...]` | Plan (default) or reclaim everything not reachable from head, config `protect`, the given roots, or a held lease. Refuses an empty root set unless `-everything`. |
| `remove [-apply] NAME` | Delete one committed leaf that is not a root and not leased. Dry run by default. |
| `archive -o FILE NAME` / `restore -i FILE [-head [-expect OLD]] NAME` | Tar of the merged view (sha256 printed); restore into a new snapshot, optionally publishing it as head by CAS. Both check space first (archive: on the backend's filesystem the full admission check, elsewhere free space for the chain's stored usage). `restore -head` does not take the publication reservation: it is the operator's override, and a publisher in flight then fails its CAS and is reclaimed. |
| `train -name TRAIN -- cmd` | Land one change through the speculative landing train TRAIN (below). cmd is run once per phase with `$BUILD_SNAPSHOTTER_PHASE` = `tip`, `prepare`, `verify`, `publish` or `discard` and its operands in `$BUILD_SNAPSHOTTER_BASE` / `$BUILD_SNAPSHOTTER_CANDIDATE`; the protocol is documented at the top of `train.go`. |
| `pin NAME -- cmd` | Keep NAME (existing or not yet committed) from sweep/remove while cmd runs. |
| `pause -reason TEXT` / `resume` | Operator stop for admissions; maintenance still works. |
| `daemon [-control PATH]` | The service (below): runs `serve` in process and executes client requests as itself. |
| `up [-f FILE] [--source REPO]` | Converge a project to its `overlayfs-pipeline.yml` (below): a new project gets its canonical repository with REPO's HEAD as the first published commit; an unchanged file changes nothing; a changed `seed` or `path` seeds a new epoch while the old generation serves; then the train is open. The client sends the file's bytes; the service never reads user paths. |
| `down PROJECT` / `down -project P -purge` | Close the train (new landings exit 75 "project is down", landings in flight cancel), wait for it to empty (bounded by `publication_wait_seconds`), release every snapshot of the project; the canonical repository and stored file stay, `up` reopens. Any client may run it; `-purge` (also delete the repository) is the operator's. |
| `ps`, `config [PROJECT]`, `logs [PROJECT]` | One line per project (state, epoch, published OID, generation, queue depth); the stored file; the project's audit records. |
| `land -project P COMMIT [ARG...]` | As a client: sends COMMIT (resolved in the caller's repository) as a thin pack against the published line, lands it, prints the published OID (stdout carries nothing else). ARGs go to the project's verify script verbatim. Following the line in a developer repository is the project entry point's business. |
| `exec -project P [-o DIR] -- cmd` | Run cmd at the published tip in a throwaway snapshot at the build path; `-o DIR`: the files cmd leaves in `$OVERLAY_LAND_OUT` come back as a tar stream the client extracts into DIR. |
| `project -project P` | Print the canonical repository and the published ref (for clients that fetch it). |
| `generation -project P` | (operator, adapter) The project's generation: the snapshot of the nearest first-parent ancestor of the published line with one in the current epoch. Sweeps and `remove` protect it for every project that is up. |

Exit status: 0 ok, 1 failure, 2 usage/config, 75 refused for now (paused, low space, lock timeout); a failing build keeps its own status. Logs go to stderr (text) and, with `log_file`, to a size-rotated JSON audit log; every record carries `component`, `op`, `invocation`, `pid`, and snapshot or build names where relevant.

## System service (`daemon`)

The pipeline runs as its own system user (`overlayfs-pipeline`, unit `overlayfs-pipeline.service`, like dockerd). Clients are the members of its group: the CLI without `-config`/`$BUILD_SNAPSHOTTER_CONFIG` sends `up down ps config logs land exec project status list head sweep` to `$BUILD_SNAPSHOTTER_CONTROL` (default `/run/overlayfs-pipeline/control.sock`, 0660). A request is one line `{"argv": [...]}` (at most 64 KiB and 5 descriptors in total, the control buffer is exactly that size and a truncated control message is refused (its descriptors are closed), within `request_timeout_seconds`; replies are written within the same deadline) with the client's stdin, stdout, stderr (and for `land` the pack) passed by SCM_RIGHTS. Every request is a typed operation checked field by field (`daemon.go` `requestSchemas`): allowed flags with value patterns, required flags, the allowed descriptor counts (4 for `land`, 4 or 5 for `up`, 3 otherwise), and positionals (`land`: a full 40/64-hex commit id, then opaque arguments for verify; `sweep`: plan only). Everything else is refused with exit 2 and is for operators: `sudo -u overlayfs-pipeline build-snapshotter CMD -config /var/lib/overlayfs-pipeline/config.json ...` (`serve init run pin train restore remove archive pause resume generation`, `down -purge`, `sweep -apply`/`-everything`). The daemon runs `build-snapshotter request-supervisor CLEANUP EXTRA build-snapshotter ARGV[0] -config C ARGV[1:]` as itself; the supervisor runs itself again as the init of a new PID namespace (in a user namespace mapping the service's uid and gid to themselves; parent-death SIGKILL from the outer supervisor), and that init starts the command, so when the command ends, or either supervisor is killed, the kernel ends every process of the request, setsid'd, daemonized or fast-forking ones too. The daemon's reaper removes every managed transient snapshot (build-, ckpt-, arch-, rest-) whose lease is free: at start, after every request (triggered, never awaited by the handler; pending triggers coalesce into one run) and every `reap_interval_seconds`. Measured: one run over 3000 snapshots takes 16-21 ms. On a client hang-up (SIGTERM from the daemon) the command gets SIGTERM (the existing cancellation chain: run removes its active snapshot, the train discards its candidate) and SIGKILL after `cleanup_timeout_seconds`; its status is relayed as `{"exit": N}`. The project adapter's mode is fixed by the daemon (`overlay-land.sh --land ...`), never taken from a request. At most `max_clients` connections are served (more get exit 75 "busy"); a stop closes every connection; accept errors (EMFILE) back off instead of stopping the daemon. The audit log records peer uid and pid of every request.

Kernel permissions, not conventions: the store (`/dev/shm/overlayfs-pipeline`, 0700), the private state, plugin socket and log (`/var/lib/overlayfs-pipeline/private`, 0700) and the canonical repositories (`/var/lib/overlayfs-pipeline/projects/<p>.git`, group-readable, `core.sharedRepository=0640`, holding the project's locks) belong to the service; `/var/lib/overlayfs-pipeline` is `root:overlayfs-pipeline 0750` and the config (`/var/lib/overlayfs-pipeline/config.json`) `root:overlayfs-pipeline 0640`, so the service can neither change nor rename over it; `projects/` is the service's (`up` stores `<p>.json` and creates `<p>.git` there). A build path is an empty 0700 mount point: trees live only in snapshots. A build command (project code, running as the service) cannot reach the store either: the mount worker covers `root`, `state`, the plugin socket's directory, the audit log's directory and the daemon's control socket directory with an empty read-only tmpfs after mounting the snapshot, binds `projects` read-only, mounts a `/proc` of the build's PID namespace, and runs the build in a further user and mount namespace, so those mounts are locked (umount, `umount -l`, `mount --move` and a read-write remount fail) and `/proc/PID/{root,cwd,fd}` of service processes are out of reach. The service has its own usrquota on /dev/shm, which admission reads. Clients read the canonical repository with `-c safe.directory=<repo>` (git refuses another user's repository otherwise; measured).

Project file `overlayfs-pipeline.yml` (in the project's repository; strict: unknown keys are errors):

```yaml
version: 1
project: openhrs                    # [a-z0-9][a-z0-9-]*
landing:                            # optional
  path: /dev/shm/openhrs-warm       # absolute, under config project_paths, not over the pipeline's own directories
  seed: tools/pipeline-seed.sh      # relative, inside the project tree, no ..
  verify: tools/pipeline-verify.sh
  limits: { speculation_depth: 8, queue_max: 128, quota: 64G }   # optional
worktree: ...                       # reserved; refused ("not implemented yet")
```

The hooks run inside the build sandbox at `path`, from the tree being built: `seed` (no arguments, `PIPELINE_TIP`) in a fresh snapshot of the published tip; `verify` (`PIPELINE_BASE`, `PIPELINE_CANDIDATE`, the landing's arguments verbatim) on the candidate; their exit codes decide, and the tree must stay clean. The pipeline knows nothing else about the project: presets, object suffixes, coverage, branch names and mirroring are the project's scripts' and entry point's business. One published line per project (`refs/heads/published` in `<p>.git`); snapshots are `<p>.<epoch>.git-<oid>`, so projects sharing a pipeline never share them (names starting with `flat-`, `build-`, `ckpt-`, `arch-` or `rest-` are refused), and a reseed (changed seed or path) starts a new epoch. A project's state is one record, `<p>.json` (the accepted file, the epoch, the down flag), replaced atomically and changed only under `locks/project-<p>.lock`; publication (ref CAS, only while the project is up and in the landing's own epoch, otherwise the landing exits 75 "project is down" / "land again"), epoch activation (only if the published line is still the seeded tip; otherwise its new tip is seeded too) and down's flag take that lock briefly. One lock order everywhere: the maintenance lock before a project's state lock. Publication and epoch activation take maintenance shared first; a sweep (and `remove`) holds it exclusive from reading the records and published lines to its last removal, so it never sees a line or epoch change halfway; discard checks containment under the state lock and runs `remove` after releasing it; up and down as a whole are serialized by `locks/project-<p>.up.lock`, and up holds the seeded snapshot's lease until its epoch is recorded. `up` creates the build path with openat2 `RESOLVE_NO_SYMLINKS` (a symlink anywhere is refused) and sets 0700 on the opened directory. `down` also cancels running `exec`s (they watch the record) and refuses new ones (75). The client's pack is indexed in a quarantine `objects/incoming-*` and moved in only when complete. A project's entry point becomes `exec build-snapshotter land -project P "$@"`.

Provisioning (`deploy/`): `install.sh --activate /opt/overlayfs-pipeline`, `provision.sh -q KIB -c CLIENT -w PATH_PREFIX` (user, group, dirs, config with `project_paths`, quota, unit; idempotent; `-n NAME` for a disposable copy); projects are created by clients with `up --source`. Group membership reaches a client's processes only in a new login session (or through `sudo -u USER`). Config fields for the daemon: `projects`, `project_paths`, `max_clients` (init default 256), `request_timeout_seconds` (10), `reap_interval_seconds` (60). Test pause points: `BUILD_SNAPSHOTTER_TEST_PAUSE=NAME:DIR` (`up-seeded`, `sweep-roots-read`, `sweep-planned`, `train-before-publish`) creates `DIR/NAME.reached` and waits for `DIR/NAME.release`. Tests reach the window between the server's Prepare and its reply with `BUILD_SNAPSHOTTER_TEST_FAULT=after-prepare` (a successful Prepare is reported as failed; the build must still remove its active snapshot) and, for `serve`, `slow-prepare` (the server holds Prepare for `BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS`, default 1). Prepare runs on a context the build's cancellation does not cut (bounded by `lock_timeout_seconds`), because containerd creates the snapshot even for a client that gave up. The build command does not inherit the lease file (the mount worker, its PID namespace's init, holds it).

## Lifecycle rules the code enforces

- Reclaiming storage goes only through `sweep` (records, then directories without a record) or `remove`; never `rm` in the backend or the state directory. Guards against a cleanup that deleted service files: `serve` refuses a backend whose `metadata.db` is gone. What a sweep protects is head, config `protect`, given roots, held leases and every project's generation, derived from its canonical repository at sweep time, so no protection record can go stale.

- Leases: every build (`build-<id>`) and every checkpoint/archive/restore transient (`ckpt-`, `arch-`, `rest-`) holds a flock in `state/leases`, inherited by the namespace. A record whose lease is free is abandoned and sweepable; a SIGKILLed client is reclaimed by the next sweep.
- Maintenance lock (`state/locks/maintenance.lock`): sweep and remove hold it exclusively; builds hold it shared only around name resolution + Prepare and around Commit + publication. A sweep never waits for a running build. Waits are bounded by `lock_timeout_seconds`; the refusal names the holder pids.
- Admission: every `maintenance_every`-th build sweeps; low space forces a sweep at most once per `maintenance_min_interval_seconds`; a failing sweep is logged and does not block; insufficient space afterwards refuses with exit 75 naming the failing check. A build's own `-generation` parent is protected from the sweep its admission runs. Other non-root bases are collectable: protect long-lived ones with `-protect` or config `protect`.
- Ticket queues: one flocked, sequence-numbered ticket file per publisher; live tickets in sequence order are the queue; tickets of dead holders are discarded. Arrival is refused at once (exit 75, "queue full") when `publication_queue_max` tickets are live.
- Publication reservation (`run -publish`): the ticket queue `state/locks/publication.queue/`; the lowest live ticket owns head from before reading it until after publishing. The wait is bounded by `publication_wait_seconds` ("publication queue saturated", naming the holder pids).
- Landing train (`train -name TRAIN`), a Mergify-style speculative merge queue on the ticket queue `state/locks/train-TRAIN.queue/`. The first `speculation_depth` landings verify at the same time, each on the candidate of the landing in front (landing k verifies tip+1+...+k), and publish strictly in ticket order, each a fast-forward from the candidate in front. Each ticket advertises `BASE CANDIDATE` to the landing behind. When the landing in front advertises another candidate (it was rebuilt) or leaves without publishing, the landings behind cancel their verification (SIGTERM, passed on by `pin` to `run`, which removes its active snapshot) and rebuild without it. A failure or "nothing to land" on a speculative base is tentative: the landing advertises its base as its candidate, so the ones behind rebuild without it at once, and the verdict becomes final only when nothing is in front and the tip is still its base. A base that is not the tip once nothing is in front (rejected landing in front, or the ref moved out of band) is rebuilt on the tip. The train pins each candidate snapshot from prepare until it exits; verification dies with the train process (parent-death SIGTERM). Waits for a speculation slot and for the landings in front are each bounded by `publication_wait_seconds` (exit 75, "queue saturated", naming the front holder). Throughput with no rejections is about `speculation_depth` landings per verification time; size `publication_wait_seconds >= queued / speculation_depth x verification time` (100 queued, depth 8, 175 s: about 2200 s), and `speculation_depth` by how many verifications the host builds at once. `speculation_depth=1` is the old serial queue.
- Lease acquisition verifies the locked inode and retries at most 6 times with exponential backoff when a concurrent sweep prunes the file.
- Checkpoint: at `checkpoint_depth` layers the merged view is copied once into `flat-<parent>` (per-parent lock), after checking space for the chain's stored usage.
- OverlayFS in a user namespace leaves `work/work` with mode 000; `serve` restores owner access before Remove/Cleanup, which otherwise left backend directories without records.

## Landing adapter (`overlay-land.sh`)

The daemon runs `overlay-land.sh` for a project with its settings in the environment (`project.go` `environ`: `OVERLAY_LAND_PROJECT REPO REF PATH SEED VERIFY LOCK PREFIX TRAIN TRAIN_FLAGS`, all required) and always fixes its mode:

```sh
overlay-land.sh --seed                       # (up) seed the published tip into <prefix><tip>
overlay-land.sh --exec [--tar-out] -- CMD... # run CMD at the tip in a throwaway snapshot at the build path
overlay-land.sh --land COMMIT [ARG]...       # land COMMIT (already in REPO); ARGs go to verify; prints the published OID
```

A landing first checks that the commit is one non-merge commit without submodule changes and not already part of the published line, then joins the project's train and implements its phases: `prepare` applies the commit to BASE with `git merge-tree` (a conflict fails, naming the files; a tree equal to BASE's is "nothing to land") and creates the candidate with `commit-tree` (committer: the change's own unless `GIT_COMMITTER_*` is set); `verify` builds in a snapshot of the nearest first-parent ancestor of the candidate that has a `<prefix><oid>` snapshot (the tip, or a verified candidate in front), pinned, runs the project's verify script there and commits `<prefix><candidate>`; an existing one is reused as the verdict; `discard` removes an unpublished candidate. Publication is `git update-ref <ref> <candidate> <base>` (CAS) under `OVERLAY_LAND_LOCK`; a CAS refused because the line moved out of band exits 75 from `publish`, and the train rebuilds the landing on the new tip. `--exec --tar-out`: CMD writes its results into the empty tmpfs `$OVERLAY_LAND_OUT` (mounted over the view path once the snapshot is bound at the build path); its stdout goes to stderr and the results come out as a tar stream.

## Migrating a live backend to this binary (not yet done; not tested live)

The new binary keeps leases in `state/leases/` and locks in `state/locks/`. A build started by an older binary has no lease there, so a new sweep would treat its active snapshot as abandoned. Drain, then switch:

1. Stop new landings at their source (the coordinator stops dispatching; the old wrapper has no pause flag).
2. Wait until no old build runs: no process holds a lock on the old `state/*.lease` files (`/proc/locks`), and the old `list` shows no `build-*` Active records that are still in progress.
3. Stop the old `serve` (SIGTERM). Write a config with `init` that points `root` at the existing backend; use a fresh `state` directory or the old one after removing its old `*.lease`, `admissions` and `*.lock` files. Start the new `serve`. It reclaims orphaned directories at startup.
4. Review `sweep` (dry run) and check that every project's generation is kept. Then run `sweep -apply`, and after that resume landings.

## Deploying

A service runs a release, never this working tree: `./install.sh [--activate] PREFIX` builds `git archive HEAD` into the immutable `PREFIX/releases/<commit12>/{build-snapshotter,overlay-land.sh,nmcensus.sh,nmcensus.py,SHA256SUMS}`; when PREFIX is not writable everything after `git archive` happens as root in a 0700 stage through `/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin` (sudo on this host keeps the caller's PATH; every deployment script calls root this way), root's own module cache `PREFIX/.gomodcache` (downloaded and verified against go.sum and the checksum database; needs network) and build cache `PREFIX/.gocache`. SHA256SUMS is written by the build step itself: it detects changes made after the install, nothing earlier. `--activate` verifies the release against its SHA256SUMS, then renames the symlink `PREFIX/current` to it; the unit execs `PREFIX/current/build-snapshotter`. Upgrading is installing and activating a new release, then `systemctl restart overlayfs-pipeline`.

## Link census (`nmcensus.sh`, `nmcensus.py`)

`nmcensus.py [--crosscheck] [--ignore-object-library NAME]... [--nm P] [--cxxfilt P] [--jobs N] PRESET BUILD_DIR LOG_DIR [TARGET...]` works on any configured CMake/Ninja tree. For every target with a link rule (`<KIND>_LINKER__<target>_<config>`, C and C++, shared, static, executable; all of them when none is named) it runs the re-configure, builds the target's objects with `ninja -k 0` (never the link), and reports own_undefined = U minus own definitions over those objects. A target with no objects of its own is measured over the objects it links, minus `--ignore-object-library` targets. A target whose objects did not all build, are missing or are unknown to ninja gets no number and its old symbol file is removed. `--crosscheck` links each target and counts linker undefined names (matched mangled or demangled) that are not in own_undefined.

`nmcensus.sh [options] OUTDIR PRESET...` runs it for `build/<PRESET>` at the tip of the published ref through `"$OVERLAY_LAND" --exec -o OUTDIR`, where `OVERLAY_LAND` is the project's landing entry point (it must accept `--exec -o DIR -- CMD`); results come back as a tar stream, so the pipeline never writes the caller's directory. It has no settings of its own.

