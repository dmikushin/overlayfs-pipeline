# overlayfs-pipeline

A workspace service for Git projects on one Linux host. It shares read-only source layers and gives each agent a writable copy-on-write folder. The engine binary, run as `workspace`, attaches such folders to native bubblewrap containers as named volumes and runs the container as the caller.

The service does not build, verify or publish commits. Run ordinary build commands in the workspace and let Git run the project's own commit hooks.

## What it is

A shared read-only source tree with a private writable layer for each workspace. A workspace retains its own changes between launches until it is released or reaped.

## Quick start

The [Hello workspace example](examples/hello/README.md) shows two containers editing the same file independently and exchanging commits through a disposable local Git remote. The [two-volume example](examples/hello-two-volumes/README.md) also verifies reuse of a shared compiler cache. See the [target Workspace specification](WORKSPACE-SPEC.md) for the intended interface.

## Project file reference

The project file is `overlayfs-pipeline.yml`, not a Docker Compose file:

```yaml
version: 1
project: example-hello
path: /dev/shm/pipeline-example-hello/workspace
folder:
  build_dirs: [build]
```

`path` is the service-side build path of the project's source snapshot, below a prefix in the service's `project_paths`. `build-snapshotter up -f overlayfs-pipeline.yml --source .` imports source from a Git checkout; it does not run project build commands. Unknown keys are errors.

## Workspace containers over named volumes

`workspace` (the engine binary under that name; bubblewrap with `--check`, b1-config-check 4e6a68f or later):

```
workspace volume create NAME DIRECTORY   # HEAD of the Git checkout becomes volume NAME
workspace up -f FILE --name NAME         # start container NAME
workspace down NAME                      # stop it; its uppers are kept
workspace ps
workspace cache create NAME SOCKET       # register an operator-approved cache socket
workspace cache rm NAME
```

A volume is a project of the service; `volume create` imports it with `up --source` (no project code runs) at the build path `<volume root>/NAME`, where the root (`--volume-root` or `$WORKSPACE_VOLUME_ROOT`) must lie under the service's `project_paths`. FILE is a native bubblewrap configuration plus `volumes: [{name, target}]` and `caches: [{name, target}]`; both are removed and the rest is validated by `bwrap --check` and later run by the `bwrap` binary unchanged; the volume binds are appended after the native options. Each attachment is a private, persistent upper (a folder owned by the caller) per caller, container and volume; containers never share a writable layer, and the next `up` of the same name reattaches the same uppers. The container runs with the caller's credentials in the caller's systemd user manager (`overlayfs-workspace-NAME.service`), never as the service user. `up` reserves the container's record and its folders and leases them before the sandbox starts, and undoes a failed start; `down` waits for the unit to exit before it drops the leases. A named cache is a socket of a cache service the operator runs; every container naming it gets that one socket bound at its target and shares the service as one trust domain (the read-only bind does not limit what clients send). `cache create` refuses the storage service's control socket under any path. Acceptance: `tests/workspace_acceptance.py` (it needs `--bwrap-bin`, and its shared-cache part needs `--redis-server`, `--storage-helper` and `--demo-home`; it fails without them). The record, registry and `ps` formats are pinned by recorded goldens in `cmd/workspace/testdata` and the `cmd/workspace` Go tests.

## Architecture

- `build-snapshotter daemon` runs under its own system user. Clients connect through its group-restricted control socket; the store and state belong to the service.
- The fuse-overlayfs fork mounts a writable folder over shared source layers. `workspace up` creates the folder and leases it on the container's unit for as long as the container runs. The service refuses to release a leased folder, and the idle reaper keeps it.
- `workspace` runs the container with the caller's credentials in the caller's systemd user manager through the `bwrap` binary; its native options decide mounts, `/tmp` and network, and the folder mounts are bound at their targets. See the [workspace reference](skills/overlayfs-pipeline/SKILL.md#workspace-containers-workspace).
- The folder's restricted agent socket is separate from the control socket. It supports workspace operations such as syncing Git objects to the service for recovery; it is not a Git remote. Workspace containers do not bind it.

## Install

Linux with user namespaces and FUSE, Go (see `go.mod`), Git and Python 3 are required. Building the fuse-overlayfs fork requires Rust. Workspace containers also need the bwrap Python module (bubblewrap 54d7fe3a6ca9 or later) and a systemd user manager. See [system service setup](skills/overlayfs-pipeline/SKILL.md#system-service-daemon) and [release installation](skills/overlayfs-pipeline/SKILL.md#deploying).

The installer builds an immutable release from the committed tree. For experimentation use a disposable instance (`deploy/provision.sh -n NAME`) and set `BUILD_SNAPSHOTTER_CONTROL` to **that instance's socket**. Clients need membership in its service group. Do not use the live instance for the example.

## Operations

| Task | Command |
|---|---|
| List projects | `build-snapshotter ps` |
| List agent folders | `build-snapshotter folder ls --json` |
| Inspect status | `build-snapshotter status -json` |
| Read the accepted project configuration | `build-snapshotter config PROJECT` |
| Read the project audit log | `build-snapshotter logs PROJECT` |
| Release an unleased folder | `build-snapshotter folder release ID` |
| Plan snapshot cleanup | `build-snapshotter sweep` |

Without a config, `up`, `down`, `ps`, `config`, `logs`, `explain`, `project`, `status`, `list`, `head`, `sweep` (plan only) and `folder` go to the daemon's control socket; every other command is the operator's or the engine's own (`build-snapshotter help` lists them). Git and its hooks own commit verification and publication.

## Limits and threat model

Use service commands to release folders and reclaim snapshots; do not remove mounted directories by hand. A tmpfs backend loses its contents on reboot; workspace recovery has its own limits and is not a substitute for saving work with Git. Command-line arguments may be visible on the host; do not pass secrets in them.

## Development

```sh
GO111MODULE=on go build -o OUT/build-snapshotter ./cmd/workspace
GO111MODULE=on go test -count=1 ./...
python3 integration_test.py OUT/build-snapshotter -k NAME
```

Put `OUT` outside the checkout. The folder acceptance tests use their own disposable service and sockets; see `tests/folder_acceptance.py`, `tests/workspace_acceptance.py` and `tests/agent_sandbox_acceptance.py` for fixture arguments.

## Repository layout

| Path | Contents |
|---|---|
| `cmd/workspace/` | daemon and snapshot lifecycle |
| `folder_*.py` | the service's folder helpers still shipped in a release: `folder_rechain.py`, `folder_safepath.py` |
| `cmd/workspace/workspace*.go` | the `workspace` command: volumes, containers, caches |
| `deploy/provision.sh`, `install.sh` | service provisioning and immutable releases |
| `examples/` | runnable project examples |
| `tests/`, `integration_test.py` | acceptance and integration tests |
| `third_party/fuse-overlayfs` | fuse-overlayfs fork (submodule) |
