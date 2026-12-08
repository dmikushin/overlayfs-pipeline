# overlayfs-pipeline

A build and landing service for Git projects on one host. It keeps a project's published line, verifies every change on a warm build tree before it is published, and gives agents (human or automated) copy-on-write worktrees of the project, all stored as overlay layers in RAM.

The operational reference, with every command, config field and lifecycle rule, is [`skills/overlayfs-pipeline/SKILL.md`](skills/overlayfs-pipeline/SKILL.md). This file is the overview.

## What it is

Three problems, one service:

- **Disk economy.** Many builds and many worktrees of one project differ from each other by a few files. The service stores the shared part once, as read-only overlay layers, and gives each build or worktree only a private upper layer for what it changes. Equal file contents across layers are one inode in a content-addressed blob store.
- **Verified landings.** A change reaches the published line only after the project's own `verify` hook passed on exactly the tree that will be published, built incrementally on a warm generation (a snapshot of the published tip with its build outputs). Publication is a compare-and-swap of a Git ref. Many landings verify at once in a speculative train and publish strictly in order.
- **Worktrees for agents.** `worktree create NAME` mounts a full, writable checkout in about the time of a mount: the lowers come from the service's layer chain, the upper and the mount belong to the caller. The mount protects the root `.git`, keeps deleted files in a bounded trash, and the reaper removes only worktrees whose work is saved.

The engine knows nothing about a project's build system. A project declares a build path, a `seed` and a `verify` script; everything else is the project's business.

## Architecture

```
 client (member of the service group)                       service user (own uid, own group)
 -----------------------------------                        ---------------------------------
 build-snapshotter up|land|exec|ps|...  --- control socket ---> build-snapshotter daemon
   (packs objects, passes fds by SCM_RIGHTS)  /run/NAME/        |-- request supervisor per request
 build-snapshotter worktree ...                control.sock     |     (own PID + user namespace; the
   = worktree.py client, as the caller                          |      kernel ends every process of it)
   mounts fuse-overlayfs (fork) itself                          |-- landing train per project
   over the service's layer chain                               |     overlay-land.sh: prepare / verify /
                                                                |     publish (ref CAS) / discard
                                                                |-- containerd overlay snapshotter (in process)
                                                                |-- wtchain = worktree.py service
                                                                |     extend / compact / gc of layer chains
                                                                `-- reaper: transient snapshots, leases
```

- **Daemon under its own user.** `build-snapshotter daemon` runs as a dedicated system user (unit `overlayfs-pipeline.service`). Clients are members of its group; the store, state and canonical repositories are protected by kernel permissions, not conventions.
- **Control socket.** One request per connection: a single line `{"argv": [...]}` plus the client's stdin, stdout, stderr (and packs) passed as descriptors. Each request is a typed operation checked field by field; anything else is refused and left to the operator.
- **Store and layers on tmpfs.** Landing snapshots live in the backend (`/dev/shm/NAME` by default) under a usrquota; worktree layer chains live in `worktree_layers`. Both are RAM: fast, and lost on reboot (see limits).
- **Canonical repository.** `projects/<project>.git`, owned by the service and readable by the group. Its `refs/heads/published` is the published line. Clients send commits as thin packs; the service never reads user paths and never touches the network for submodules (it keeps mirrors).
- **The fuse fork.** `third_party/fuse-overlayfs` is a fork of fuse-overlayfs with options the worktree mode needs: `protect=.git`, `trash=`/`trash_max=`, `threads=N`, `private_lower_links`, and refusal of unknown options.
- **The request supervisor.** Every client request runs as `build-snapshotter request-supervisor ...`, the init of a new PID namespace: when the request ends or its client hangs up, nothing it started survives.
- **The train.** A Mergify-style speculative merge queue per project: the first `speculation_depth` landings verify concurrently, each on the candidate of the one in front, and publish in ticket order; a rejection in front makes the ones behind rebuild without it.
- **Builds in a minimal root.** `seed`, `verify` and `exec` run in a private mount, PID, user and (by default) network namespace with only the system directories, the project's repository and its declared cache volumes and mounts visible.

## Install

Requirements: Linux with user namespaces, Go (see `go.mod`), Git, Python 3, util-linux `nsenter`, sudo for provisioning, and a Rust toolchain to build the fuse fork.

```sh
git clone --recurse-submodules <this repository> && cd overlayfs-pipeline
./install.sh --activate /opt/overlayfs-pipeline          # immutable release PREFIX/releases/<commit12>, PREFIX/current -> it
deploy/build-fuse-overlayfs.sh PREFIX_FOR_FUSE           # the fork's binary, for worktree mode
deploy/provision.sh -q QUOTA_KIB -c CLIENT_USER -w /dev/shm -L WORKTREE_LAYERS_DIR
```

- `install.sh [--activate] PREFIX` builds the committed `HEAD` (via `git archive`, so uncommitted edits never reach a release) into `PREFIX/releases/<commit12>/{build-snapshotter,overlay-land.sh,worktree.py,SHA256SUMS}`. A release is never overwritten. When PREFIX is not writable by you, everything after `git archive` runs as root with an empty environment. `--activate` verifies the release against its `SHA256SUMS` and atomically repoints `PREFIX/current`.
- `deploy/provision.sh` creates (idempotently) the system user and group, `/var/lib/NAME` with its config, the store directory, the quota, and the systemd unit, then enables and starts it. `-n NAME` makes a disposable second instance; `-N` skips starting it. Clients get the group in a new login session.

Upgrading is `install.sh --activate PREFIX` of a new commit: it hands the daemon's sockets over to a daemon of the new release (`build-snapshotter handover PREFIX`, also `systemctl reload`); requests in flight finish on the old one. A daemon from before the handover needs one `systemctl restart`.

## Quick start

1. Add `overlayfs-pipeline.yml` to the project's repository:

   ```yaml
   version: 1
   project: example
   landing:
     path: /dev/shm/example-warm
     seed: tools/pipeline-seed.sh
     verify: tools/pipeline-verify.sh
   worktree:
     root: /dev/shm
     name: w-{name}-example
   ```

   with two plain scripts (outputs go to an ignored directory; the tree must stay clean):

   ```sh
   #!/bin/sh
   # tools/pipeline-seed.sh: build the published tip once
   set -eu
   mkdir -p out && cc -O2 -o out/hello src/hello.c
   ```

   ```sh
   #!/bin/sh
   # tools/pipeline-verify.sh: rebuild what changed, compare the output
   set -eu
   [ out/hello -nt src/hello.c ] || cc -O2 -o out/hello src/hello.c
   ./out/hello > out/actual.txt && cmp out/actual.txt tests/expected.txt
   ```

2. Bring the project up (first time: the repository's `HEAD` becomes the first published commit and is seeded):

   ```sh
   build-snapshotter up -f overlayfs-pipeline.yml --source .
   build-snapshotter ps
   ```

3. Work in a worktree, commit, land:

   ```sh
   build-snapshotter worktree --project example create fix-1     # mounted at /dev/shm/w-fix-1-example
   cd /dev/shm/w-fix-1-example && $EDITOR src/hello.c && git commit -am 'fix'
   build-snapshotter land -project example "$(git rev-parse HEAD)"  # prints the published OID, or why not
   ```

4. Run a command at the published tip in a throwaway snapshot, with results copied out:

   ```sh
   build-snapshotter exec -project example -o results -- sh -c 'cp out/hello "$OVERLAY_LAND_OUT"/'
   build-snapshotter exec -project example -commit HEAD -- ./out/hello    # an unpublished commit of yours
   ```

5. When done: `build-snapshotter worktree remove fix-1` (never `rm -rf` a worktree: it is a mount).

## Project file reference

`overlayfs-pipeline.yml`, strict: unknown keys are errors. `up` sends the file's bytes; the service stores it.

| Key | Meaning |
|---|---|
| `version` | `1` |
| `project` | name, `[a-z0-9][a-z0-9-]*` |
| `restart` | `unless-stopped` (default): the daemon restores a project that is up after its store was lost; `no`: it does not |
| `landing.path` | absolute build path, under the config's `project_paths`; builds see the snapshot there |
| `landing.seed` | script in the tree, relative, no `..`: builds the published tip into a new generation |
| `landing.verify` | script in the tree: decides a candidate by its exit status; gets `PIPELINE_BASE`, `PIPELINE_CANDIDATE` and the landing's arguments |
| `landing.limits` | optional `speculation_depth`, `queue_max`, `quota` (bytes of the project's snapshots) |
| `landing.caches` | optional `{NAME: DIR}` cache volumes kept across snapshots and epochs; hooks get `PIPELINE_CACHE_<NAME>` |
| `landing.network` | optional, default `false` (loopback only); `true` gives builds the host network |
| `landing.mounts` | optional host directories bound read-only; each must lie under the operator's `allowed_mounts` |
| `worktree.root` | where worktree mountpoints are created; under `project_paths` |
| `worktree.name` | mountpoint name pattern with exactly one `{name}` |
| `worktree.quota` | optional bytes of the project's lower layers |
| `worktree.idle_reap_hours` | a worktree idle that long with all its work saved is removed by its owner's reaper; `0`: never |
| `worktree.durable_refs` | refs whose history counts as saved, besides the published one |
| `worktree.trash_hours`, `worktree.trash_max_bytes` | trash retention (default 24 h) and size per worktree (default 1 GiB) |

A changed `seed` or `path` starts a new epoch: the new generation is seeded while the old one keeps serving. Details, including claims between projects and what a build sees: SKILL.md, "System service".

## Operations

| Task | Command |
|---|---|
| Overview of projects | `build-snapshotter ps` (state, epoch, published OID, generation, queue depth, restores in progress) |
| Store, space, quota | `build-snapshotter status [-json]`, `list [-usage]`, `head` |
| Audit records | `build-snapshotter logs [PROJECT]`; the daemon's JSON audit log records peer uid and pid of every request |
| Stored project file | `build-snapshotter config [PROJECT]` |
| Why a landing failed | the refusal names the cause; a rejected candidate's verify output is kept in `<projects>/<project>.rejected/`. `explain REQUEST|COMMIT|TRAIN:TICKET` names who, when, phase, outcome and cause of one request |
| Reclaim snapshots | `sweep` (plan) as a client; `sweep -apply` as the operator. Reclaiming goes only through `sweep` and `remove`, never `rm` |
| Layer chains | `build-snapshotter wtchain -project P -op gc` (plan); `-op gc -apply`, `compact`, `dedup -apply` are the operator's; the daemon extends, compacts and collects after every landing |
| Stop / restart a project | `down PROJECT` closes the train, lets the landings in it finish, marks the project down, deleting nothing; `up` reopens; `down -project P -purge` (operator) deletes it |
| Pause admissions | `pause -reason TEXT` / `resume` (operator) |
| Rollback | the published line: `restore -head` of an archived snapshot (operator, CAS). The service: `install.sh --rollback [RELEASE] PREFIX` re-points `current` to the previous (or named) release after its `check-state` accepted the state on disk, then restarts the unit |
| Handover | `install.sh --activate` hands the sockets to the new release's daemon; the old one finishes its requests in flight and exits |
| Worktrees | `worktree ls`, `status [NAME]`, `remount`, `recover`, `verify`, `undelete NAME [PATH...]`, `remove NAME [--discard]` |
| Reaper timer | `worktree reaper install` installs the user's systemd timers: a 60 s mount watcher (`reap --mounts-only --apply`) and a 15 min reaper (`reap --apply`); `worktree reaper print` shows them |
| Quota precondition | `build-snapshotter check-quota-mount PATH` (run by `provision.sh` and the unit's `ExecStartPre`): exit 0 when PATH's filesystem is mounted with `usrquota`, else exit 1 with the fstab line that adds it |
| Quotas | the service's usrquota on the store (`provision.sh -q KIB`, re-applied by the unit at every start; `user_quota=required` fails closed), `landing.limits.quota` per project, `worktree.quota` for layers, `max_backend_bytes` in the config |
| Store's quota mount | `build-snapshotter check-quota-mount PATH` checks that PATH's filesystem is mounted with user quota accounting (usrquota, `quota` or `usrjquota=` in its mount options: per-mount or super options). The unit runs it first, as an `ExecStartPre` on the store's filesystem, and `provision.sh` runs the same check before it creates anything, so the service does not start on a filesystem that cannot hold its quota. Exit 0: accounting is on. Exit 1: it is off, and the fstab line with `usrquota` added is printed for `/etc/fstab`; if the mount's fstab line cannot be derived, exit 1 names why. Exit 2: usage (it takes exactly one PATH). When it fails, the operator adds the printed line to `/etc/fstab`, remounts the filesystem (`mount -o remount PATH`; a `/dev/shm` that comes back from a reboot without the option is the usual case), runs `provision.sh` again and starts the unit. Without the option the unit's next step, `setquota` (its failure ignored), applies no limit, and every build is refused with 75 |

Operator commands run as the service: `sudo -u overlayfs-pipeline build-snapshotter CMD -config /var/lib/overlayfs-pipeline/config.json ...`. Exit status everywhere: 0 ok, 1 failure, 2 usage or configuration, 75 refused for now (paused, low space, lock timeout, project down or restoring).

## Limits and threat model

- **One uid for owner and agents.** Worktrees, uppers, trash and registrations belong to the calling uid. Anything running as that uid can do what the owner can: delete its own uppers and trash directly, run `down`, `worktree remove --discard`. The engine makes mistakes harmless (trash, refusal to remove unsaved work, `down` deletes nothing, idempotent `up`, audit of every request) but does not authenticate the owner against its own agents.
- **argv is visible.** Command lines of clients and of the service are readable by every local user through `/proc`; do not put secrets in arguments to landings or `exec`.
- **tmpfs loses state on reboot.** Snapshots, generations, worktree layers and worktree uppers are RAM. After a reboot the daemon detects the lost store (store id mismatch), restores generations of projects with `restart: unless-stopped`, and lists lost worktrees as `lost (store cleared at T)`. Uncommitted work in a lost upper is gone; commits only a lost worktree knew are kept as `refs/overlayfs-pipeline/lost/...` refs in the user's repository.
- **What the engine protects:** the published line (only verified candidates, ref CAS); the store, state and canonical repository from clients and from project builds (kernel permissions, locked covering mounts, minimal build root, no network by default); other projects' claims and caches; a worktree's `.git` and its upper-only files against the owner's own careless processes (protect, trash, reaper rules); space (admission, quotas, bounded sweeps).
- **What it does not protect:** a same-uid process intending harm; data an outside writer pushes out of a shared tmpfs; ignored files and build outputs in worktrees across a reboot; secrets in argv; correctness of the project's own `verify` hook; hole punch and in-place overwrite without truncation in worktrees.

## Development

```sh
GO111MODULE=on go build -o OUT/build-snapshotter ./cmd/build-snapshotter   # OUT outside the checkout: the layout test flags stray files
GO111MODULE=on go test -count=1 ./...
go vet ./...
python3 integration_test.py OUT/build-snapshotter           # every scenario (long; disposable fixtures under /dev/shm)
python3 integration_test.py OUT/build-snapshotter -k NAME    # one scenario, e.g. repo_layout or engine_has_no_project_identifiers
python3 integration_test.py OUT/build-snapshotter --via-daemon
deploy/negative-controls.py MUTDIR [NAME...]                 # each protection removed in turn; its scenario must fail
deploy/selftest-isolation.sh --negative                      # sudo: kernel-permission checks with a disposable system user
tests/selftest-worktree-crossuid.sh TREE                     # sudo: service and client as different uids
python3 tests/fuse_overlayfs_regress.py FUSE_BINARY          # the fork's regression suite
```

Tests never touch a live service: each scenario runs its own daemon on its own socket and directories. Every safety mechanism has a negative control (a mutant in `deploy/negative-controls.py`). The worktree scenarios need the fork's binary from `deploy/build-fuse-overlayfs.sh` (`$WT_TEST_FUSE`).

## Repository layout

| Path | Contents |
|---|---|
| `cmd/build-snapshotter/` | the `build-snapshotter` binary's Go sources (daemon, snapshotter, train, admission, publication, supervisor, store loss), `package main` |
| `worktree.py` | worktree mode: `worktree` client (runs as the caller) and `wtchain` service side (layer chains, registry, import) |
| `overlay-land.sh` | landing adapter: seed, exec, and the train phases of a landing |
| `install.sh` | immutable releases |
| `deploy/` | `provision.sh`, the systemd unit, the fuse fork's build script, isolation self-test, negative controls, a raw control-socket client |
| `tests/` | stress and measurement tools, the predecessor tool `legacy_wt.py` as an import fixture, fixture guard, cross-uid self-test |
| `integration_test.py` | the integration scenarios (including `repo_layout`); Go unit tests live in `cmd/build-snapshotter/*_test.go` |
| `skills/overlayfs-pipeline/SKILL.md` | the operational reference |
| `third_party/fuse-overlayfs` | the fuse-overlayfs fork (submodule) |
