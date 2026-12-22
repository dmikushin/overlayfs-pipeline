# overlayfs-pipeline

## What it is

A single-host workspace service for agents and their owner. `workspaced` is the daemon: it runs as its own
system user and keeps a snapshot store of read-only bases, each with a private writable layer per container.
`workspace` is the user program: it starts native bubblewrap containers that attach the bases at named
targets. An attachment is either a `git` base — the service's checkout of a Git repository whose published
commit is its version — or a `cache`, a Unix socket of a cache service the operator runs. Git owns commits,
hooks, remotes and publication; the service neither runs project builds nor judges commits, and nothing in it
is specific to one project.


## Quick start

Two things are needed besides the release: a disposable service *instance* (its own user, group, store and
control socket) and a `project_paths` prefix the service's build paths may live under. `provision.sh -w` sets
that prefix — but only when it creates the config, so give it on the first run, and use the same `-p` prefix
that `install.sh` used:

```sh
./install.sh --activate /opt/overlayfs-pipeline-exp            # builds and activates PREFIX/current
deploy/provision.sh -n overlayfs-pipeline-exp -c "$USER" -q 4194304 \
  -p /opt/overlayfs-pipeline-exp -w /dev/shm/overlayfs-pipeline-exp/gits
export BUILD_SNAPSHOTTER_CONTROL=/run/overlayfs-pipeline-exp/control.sock

# A base: the HEAD of a Git checkout, checked out by the service at <git root>/NAME.
# --git-root (or $WORKSPACE_GIT_ROOT) is a directory under that project_paths prefix that exists
# and belongs to the service user. `workspace config` prints the instance's config if unsure.
workspace git create src ~/src/repo --git-root /dev/shm/overlayfs-pipeline-exp/gits
workspace git ls

# A container attaching the base
cat > app.yml <<'YML'
from: host
gits:
  - {name: src, target: /work/src}
options:
  - {unshare-all: []}
  - {die-with-parent: []}
  - {clearenv: []}
  - {setenv: [PATH, /usr/bin:/bin]}
  - {ro-bind: [/usr, /usr]}
  - {symlink: [usr/bin, /bin]}
  - {symlink: [usr/lib, /lib]}
  - {symlink: [usr/lib, /lib64]}
  - {proc: [/proc]}
  - {dev: [/dev]}
  - {chdir: [/work/src]}
command: [/bin/sh, -c, "git status --short && exec sleep infinity"]
YML
workspace up -f app.yml --name app
workspace ps
workspace logs app
workspace down app
workspace rm app
```

An *overlay* base is any directory rather than a Git checkout: `workspace overlay create NAME DIR` tars DIR
(a quiescent tree, not a live upper) into the service, `workspace overlay ls` lists the bases and `workspace
overlay rm NAME` removes one, refusing while a container attaches it. A container attaches it with `overlays:`
in place of or beside `gits:`, the same way and with the same private writes. A folder is pinned to the base's
version at `up` (`NAME.<epoch>.dir-<N>`), and its changes are snapshotted at most a minute after they are made: a
store loss brings the folder back as of its last snapshot.

Overlay archives share a service-wide budget of 32 GiB of logical tar bytes and 4096 slots for base
archive directories and tar files. Each upload reserves its full declared length and two slots until
publication or cleanup, even if the import later proves to be a no-op. These are archive-store limits,
not limits on the unpacked snapshot backend. Admission reclaims abandoned staging files; `sweep -apply`
reclaims obsolete archives and seed markers once their snapshots are gone, keeping the current version
and every version a folder still references. A slow upload does not hold a base lock.

Edits inside a container stay in its own layer; two containers on one base never see each other's writes.
`git status`, `git add` and `git commit` work at the target of a `git` attachment, with the repository's own
hooks. `workspace rm` removes a stopped container and its layers and keeps the base; it refuses a layer whose
last shadow does not prove it clean unless `--discard` is given. `workspace git rm` refuses while the caller's
containers still attach the base and names them.

A *cache* is added by naming it in the container file and registering the operator's socket first:

```sh
workspace cache create cc /run/cache/redis.sock        # an operator-run service's Unix socket
# ... then add to app.yml:
#   caches:
#     - {name: cc, target: /run/cache/redis.sock}
```

## Project file reference

A `git` base is a project of the service: `overlayfs-pipeline.yml` in its repository (strict; an unknown key
is an error), `[a-z0-9][a-z0-9-]{0,63}` as its name.

```yaml
version: 1
project: example
path: /dev/shm/overlayfs-pipeline/gits/example   # absolute, below a configured project_paths prefix
restart: unless-stopped                          # optional: unless-stopped (default) | no
folder:                                          # optional; agent folders
  lease_idle_seconds: 300
```

`workspace git create` writes this file itself and imports the checkout; every key, its default and its
effect is in [the settings reference](skills/overlayfs-pipeline/SKILL.md#settings-reference). `restart:
unless-stopped` makes the daemon re-seed a base that is up after a store loss; `path` is the build path the
service checks the tree out into, not a sandbox target.

## Workspace containers over named git bases

A document defines one container. Workspace reads `gits` and `caches` from it and nothing else: every
remaining field is the native bubblewrap configuration. `up` removes `gits` and `caches`, validates the rest
with the release's `bwrap --check` before anything is reserved, and runs it with `bwrap` unchanged
(`bwrap --check` on the whole file refuses `gits`/`caches` as unknown keys; that is why they are removed first).

```yaml
from: host
gits:
  - {name: src, target: /work/src}
caches:
  - {name: cc, target: /run/cache/redis.sock}
options:
  - {unshare-all: []}
  - {die-with-parent: []}
  - {clearenv: []}
  - {setenv: [PATH, /usr/bin:/bin]}
  - {ro-bind: [/usr, /usr]}
  - {symlink: [usr/bin, /bin]}
  - {symlink: [usr/lib, /lib]}
  - {symlink: [usr/lib, /lib64]}
  - {proc: [/proc]}
  - {dev: [/dev]}
  - {chdir: [/work/src]}
command: [/bin/sh, -c, "git status --short && exec sleep infinity"]
```

Each `gits` entry becomes a bind of the base's private layer at its `target`, and each `caches` entry a
read-only bind of the registered socket: one private, persistent layer per caller, container and base, which
the next `up` of the same name reattaches. The container runs as the caller in the caller's systemd user
manager (`overlayfs-workspace-NAME.service`); `up --bwrap BIN` or `$BWRAP_BIN` chooses the bubblewrap binary.
`tests/workspace_acceptance.py` holds the formats the code is tested against.

## Architecture

`workspaced` serves the containerd OverlayFS plugin on a socket and the clients on the control socket
(`$BUILD_SNAPSHOTTER_CONTROL`), runs the reaper, the background sweep and the recovery pass, and starts a
request's command in its own supervisor, PID namespace and session. `workspace` never touches the service's
files: its queries are typed requests on the control socket, checked field by field before anything runs.
`internal/engine/` is the library both programs link.

## Install

Linux with user namespaces and FUSE, Go (see `go.mod`), Git and Python 3. `deploy/provision.sh -n NAME`
creates a service instance (user, directories, config, unit); `install.sh [--activate] PREFIX` builds an
immutable release — `workspaced`, `workspace` and the pinned forks as `bin/fuse-overlayfs` and `bin/bwrap` —
and `--activate` hands a serving daemon over to it without cutting a request. A rollback is
`install.sh --rollback PREFIX`. Details: [SKILL.md](skills/overlayfs-pipeline/SKILL.md#install-provision-unit-releases).

## Operations

| Need | Command |
|---|---|
| List my containers | `workspace ps` |
| List the bases | `workspace git ls` |
| Read my container's output | `workspace logs NAME` |
| Remove a stopped container | `workspace rm NAME [--discard]` |
| Remove an unattached base | `workspace git rm NAME` |
| Service state | `workspace status -json` |
| One request's history | `workspace explain REQUEST` (or `COMMIT`) |
| The service's audit records | `workspace service-logs [-project P]` |
| Plan snapshot cleanup | `workspace sweep` (the plan; `workspaced sweep -apply` applies it) |
| Release a folder | `workspace folder release ID` |

The service maintains itself: a background sweep, a sweep asked for by admission, and a reaper of abandoned
transients. See [Operations](skills/overlayfs-pipeline/SKILL.md#operations).

## Limits and threat model

One uid for owner and agents: there is no authentication inside the service, so every agent-side check is a
mistake-limiter, not an identity check. A cache attachment is one trust domain shared by every container
that names it. Arguments are visible in the process list to every uid, so pass secrets in a file. A tmpfs
backend loses its contents on reboot; the saved folder shadows are a bound, not a backup. The service's files
are 0700 under its own uid and group. **argv is not a place for secrets.** Details:
[Kernel permissions and the threat model](skills/overlayfs-pipeline/SKILL.md#kernel-permissions-and-the-threat-model).

## Development

```sh
GO111MODULE=on go build -tags testhooks -o OUT/ ./cmd/workspaced ./cmd/workspace   # test build for integration_test.py
GO111MODULE=on go test -count=1 ./...
python3 integration_test.py OUT/workspaced -k NAME
deploy/negative-controls.py MUTDIR [NAME...]
```

See [Build and test](skills/overlayfs-pipeline/SKILL.md#build-and-test) and
[Developer reference](skills/overlayfs-pipeline/SKILL.md#developer-reference).

## Repository layout

| Path | Contents |
|---|---|
| `cmd/workspaced/`, `cmd/workspace/` | the two programs: the daemon and the service-side commands; the user program |
| `internal/engine/` | the engine as a library: snapshots, admission, maintenance, the Git base, the workspace commands |
| `cpp/` | the C++ port of the engine and its tests; `cpp/tests/` and `tests/` also hold the Go recorders that produce its expected values |
| `deploy/` | `provision.sh`, the systemd unit, the release helpers, the fuse-overlayfs build, the isolation self-test |
| `examples/` | runnable containers over one or two Git bases, with a shared cache |
| `tests/` | acceptance harnesses, fixtures, the R4/B6 lists, the mutation drivers |
| `install.sh` | builds an immutable release under `PREFIX/releases/<commit12>/` |
| `third_party/fuse-overlayfs`, `third_party/bubblewrap` | the pinned fork of each, built into the release's `bin/` |
