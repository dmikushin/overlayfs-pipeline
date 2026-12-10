# overlayfs-pipeline

A workspace service for Git projects on one Linux host. It shares read-only source layers and gives each agent a writable copy-on-write folder. The bwrap launcher mounts that folder at the project's configured path and runs the agent's command there.

The service does not build, verify or publish commits. Run ordinary build commands in the workspace and let Git run the project's own commit hooks.

## What it is

A shared read-only source tree with a private writable layer for each workspace. A workspace retains its own changes between launches until it is released or reaped.

## Quick start

The [Hello workspace example](examples/hello/README.md) contains a real project file, a small buildable program and a repository-owned `pre-commit` hook. It shows how to register the project, open it in bwrap, commit a change and reopen the same workspace. The example does not require a Git remote.

## Project file reference

The project file is `overlayfs-pipeline.yml`, not a Docker Compose file:

```yaml
version: 1
project: example-hello
path: /dev/shm/pipeline-example-hello/workspace
folder:
  build_dirs: [build]
sandbox:
  network: false
```

`path` is the workspace's absolute path **inside bwrap**, below a prefix in the service's `project_paths`. `build-snapshotter up -f overlayfs-pipeline.yml --source .` imports source from a Git checkout; it does not run project build commands. Unknown keys, including the retired `landing:` section, are errors.

## Architecture

- `build-snapshotter daemon` runs under its own system user. Clients connect through its group-restricted control socket; the store and state belong to the service.
- The fuse-overlayfs fork mounts a writable folder over shared source layers. The launcher requests the folder and takes a lease for the duration of the sandbox. The service refuses to release a leased folder, and the idle reaper keeps it.
- `deploy/agent_sandbox.py` calls `bwrap.spawn()` with the folder's mount, read-only system directories and a private, size-limited `/tmp`. It does not mount the control socket or the owner's home. Network access is off by default. See the [launcher reference](skills/overlayfs-pipeline/SKILL.md#agent-sandbox-launcher-deployagent_sandboxpy) for the options.
- The folder's restricted agent socket is separate from the control socket. It supports workspace operations such as syncing Git objects to the service for recovery; it is not a Git remote.

## Install

Linux with user namespaces and FUSE, Go (see `go.mod`), Git and Python 3 are required. Building the fuse-overlayfs fork requires Rust. The sandbox launcher also needs the bwrap Python module. See [system service setup](skills/overlayfs-pipeline/SKILL.md#system-service-daemon) and [release installation](skills/overlayfs-pipeline/SKILL.md#deploying).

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

## Limits and threat model

Use service commands to release folders and reclaim snapshots; do not remove mounted directories by hand. A tmpfs backend loses its contents on reboot; workspace recovery has its own limits and is not a substitute for saving work with Git. Command-line arguments may be visible on the host; do not pass secrets in them.

## Development

```sh
GO111MODULE=on go build -o OUT/build-snapshotter ./cmd/build-snapshotter
GO111MODULE=on go test -count=1 ./...
python3 integration_test.py OUT/build-snapshotter -k NAME
```

Put `OUT` outside the checkout. The folder acceptance tests use their own disposable service and sockets; see `tests/folder_acceptance.py` and `tests/agent_sandbox_acceptance.py` for fixture arguments.

## Repository layout

| Path | Contents |
|---|---|
| `cmd/build-snapshotter/` | daemon and snapshot lifecycle |
| `worktree.py` | worktree tooling and source layer chains |
| `deploy/agent_sandbox.py` | bwrap workspace launcher |
| `deploy/provision.sh`, `install.sh` | service provisioning and immutable releases |
| `examples/` | runnable project examples |
| `tests/`, `integration_test.py` | acceptance and integration tests |
| `third_party/fuse-overlayfs` | fuse-overlayfs fork (submodule) |
