# Workspace: functional specification

**Status:** target contract, not a description of the current implementation. Commands and configuration below define acceptance criteria. The final section separates agreed behavior from decisions still open.

## 1. Purpose

Workspace gives each developer or agent a bwrap container with its own writable view of one or more named volumes. Two containers can use the same volume without seeing each other's writes. A user edits, builds, tests and commits in the same container; there is no separate build mode or worktree mode.

Workspace owns volume storage, attachment, and container lifecycle. Bubblewrap owns the native container configuration and execution. Git owns commits, hooks, remotes and publication. Workspace does not run project builds, judge commits, or publish them.

## 2. Objects and ownership

| Object | Meaning | Lifetime |
|---|---|---|
| Volume | A named, service-owned, read-only base created from a source directory. It is not a running container or a live bind to that directory. | From `volume create` until explicit removal. The base cannot be removed while a retained container attachment references it. |
| Container | A named instance owned by an authenticated caller. It has one native bwrap definition and zero or more named volume attachments. The same name under a different owner identifies a different container. | From the first successful `up` until explicit removal. The running process can exit without deleting the instance. |
| Attachment | A volume name and an absolute target in one container, with that container's own writable layer. Writes, deletions and build outputs affect only that layer. | Survives process exit, `down`, and the next `up` of the same instance. Explicit removal is separate from stopping. |
| Running process | One bwrap instance per running named container. Workspace attaches the folders before the command runs and detaches them after the process exits. | Starts on `up`; ends on command exit or `down`. The shared volume has no process of its own. |

Persistent here means independent of the container process, not independent of the storage backend. If the operator selects volatile storage, Workspace must state that limitation and report loss rather than silently recreating an empty layer as if it were the original.

### Git volumes and named caches

A volume is a Git source: a read-only base plus a private writable layer per container. Source edits and local commits are user work; Workspace never discards them to refresh a build. Shared Git objects are read-only; private Git state lives in the container's layer.

A compiler cache is not a volume. It is a **named cache**: a Unix socket of a shared cache service that the operator runs outside Workspace, for example a Redis-compatible server that listens only on that socket. `workspace cache create NAME SOCKET` registers an **operator-approved** endpoint for the caller; registering a socket is the operator's statement that every container naming it may use that service. Workspace refuses the storage service's control socket (the configured `BUILD_SNAPSHOTTER_CONTROL` and the default `/run/overlayfs-pipeline/control.sock`), also through a symlink, `..`, a hard link or a bind of the same socket, and otherwise does not judge what a socket serves. Container YAML attaches the cache by name under `caches`. Every container naming the same cache reaches the same service, so one container's compiled results serve the others, including fresh build directories.

| Aspect | Named cache |
|---|---|
| Endpoint | Only the recorded socket, bound at the declared target. The bind is read-only only in that the container cannot replace the target: connecting to a socket ignores a read-only mount, so it does **not** restrict what a client sends. The service's directory, its database files and its TCP ports are not exposed; containers keep their own network namespace. |
| Trust | All containers naming one cache, under the caller's uid, form one writable trust domain: each can store, overwrite or delete any entry the service lets its clients touch, and so can poison another container's results. Workspace adds no isolation between them; the service's own access control is the only limit (the example allows only the four key commands the storage helper uses on its key prefix, so clients cannot flush, reconfigure or stop the server, but can still overwrite entries). |
| Lifetime | Owned by the operator. Workspace does not start, stop, configure or clear the service. `down` of one container leaves the service to the others; `cache rm` forgets the name only. |
| Consumer | The compiler launcher, configured by native environment fields. Workspace does not invoke the launcher or the build system. |
| Failure | A missing name, a path that is no longer the registered socket (another inode) or a control socket fails `up` before the payload starts. The check and the bind are separate steps, so a swap between them by the same uid is not detected. |

The [two-volume example](examples/hello-two-volumes/README.md) uses a disposable server, the launcher's remote-only mode and its Redis storage helper, and a fresh `/tmp/build` in each container, so a reused result can only come from the shared service.

## 3. Container file

A document defines one container. Workspace consumes **only** `volumes` and `caches`. It passes all other fields to the native bwrap configuration API. There is no Workspace wrapper section and no Workspace copy of the bwrap option list, defaults, or validators. The canonical reference is `docs/configuration.md` in `dmikushin/bubblewrap`, introduced with the unified configuration catalog at `54d7fe3a6ca9`; the CLI form `bwrap --check FILE` (b1-config-check `4e6a68f`) parses and validates a document without starting it, and that is how `up` validates before it reserves anything.

```yaml
from: host
volumes:
  - name: hello-src
    target: /work/src
caches:
  - name: hello-cache
    target: /run/cache/redis.sock
options:
  - ro-bind: [/usr, /usr]
  - ro-bind-try: [/lib64, /lib64]
  - proc: [/proc]
  - dev: [/dev]
command: [/usr/bin/sleep, infinity]
```

This example illustrates the format; the exact runtime mounts needed for an executable depend on the host or image. `command` is the native literal argument vector, not shell text. Other native fields, including `writable`, retain bwrap semantics; `writable` describes the image root, not a Workspace volume. Workspace preserves the order and repetition of native operations and the text of scalar arguments.

`caches`, when present, is a list of `{name, target}` entries naming recorded caches; the same name and target rules apply, and cache targets must not overlap volume targets.

`volumes`, when present, is a list of `{name, target}` entries. Names must refer to existing volumes. Targets must be canonical absolute container paths other than `/`. Workspace rejects duplicate volume names, duplicate or nested targets, and conflicts with its own managed mounts. It must not silently replace a native operation to resolve a conflict. It validates the complete configuration and authorization before starting the payload. An invalid native field is a bwrap configuration error; a missing volume is a Workspace error.

## 4. Commands

The public executable is **`workspace`**, implemented in Go. The table includes proposed names for the removal and diagnostics commands; the core create/up/down syntax is agreed.

What exists today, so a reader can tell the contract from the state: the engine binary, invoked under the name `workspace`, carries the whole surface - `volume create`, `cache create NAME SOCKET`, `cache rm NAME`, `up`, `down`, `ps` and the hidden `bridge` the container's unit runs (`cmd/workspace/workspace_command.go`, `*_up.go`, `*_bridge.go`, `*_volume.go`, `workspace.go`). `install.sh` installs that one binary under the name `workspace` (copy, so its SHA256SUMS entry matches `build-snapshotter`'s) and `main.go` dispatches on `argv[0]`; the file manifest no longer carries a Python client. `volume ls`, `volume rm`, `rm` and `logs` do not exist yet. The Go engine also carries `folder adopt-worktree` (the legacy migration, `cmd/workspace/folder_adopt_worktree.go`), which the workspace commands do not wrap, and `run -commit`, which stays internal as the way a volume's source snapshot is materialized.

| Command | Contract |
|---|---|
| `workspace volume create NAME DIRECTORY` | Create a named base from the Git checkout in the explicit host directory. `.` is a valid positional argument. No `--source` and no container launch. A duplicate name does not overwrite an existing base. |
| `workspace cache create NAME SOCKET` | Register an operator-approved Unix socket under NAME, recording its resolved path and inode. Refuse a path that is not a socket, the storage service's control socket under any path, and a duplicate name. |
| `workspace cache rm NAME` | Forget the name. The service and its socket are untouched. |
| `workspace volume ls` | List volume names and their attachment counts. |
| `workspace volume rm NAME` | Remove an unreferenced volume. If a running **or stopped** container still references it, refuse and identify that container. |
| `workspace up -f FILE --name NAME` | Create or restart the caller's named container. Resolve volumes from `FILE`, not a `--volume` flag. Reuse existing private layers. Refuse a second running instance of the same name. Report startup failure as failure, not merely successful submission to systemd. |
| `workspace down NAME` | Stop the named container, confirm the process has exited, then detach its mounts. Keep private layers. Repeating the operation for an already stopped container succeeds without changing its data. If the service cannot confirm exit, it must not detach. |
| `workspace rm NAME [--discard]` | Remove a stopped container and its attachment records, not the bases. Refuse a running container; refuse to delete retained user changes unless the caller explicitly requests discard. |
| `workspace ps` | Show the caller's container names, states, attached volumes and last exit result when known. Distinguish stopped, failed and unknown; a failed systemd query is not evidence that a container stopped. |
| `workspace logs NAME` | Show stdout/stderr and the recorded exit result for the container, subject to normal ownership checks. |

For a retained container, `up` must not silently replace or discard an attachment when a file changes. The initial contract rejects a changed attachment set or changed target until the user has explicitly dealt with the old layer. A different command or native option does not create a second writable layer. No `project`, `volume`, or `path` top-level field substitutes for `volumes` in this file.

## 5. Start, stop, and recovery

1. Workspace validates the native definition and every volume reference. It reserves the container identity and protects all referenced layers before starting the payload. Concurrent starts of the same owner/name cannot both win.
2. Workspace mounts every private view at its declared target and starts bwrap under the caller's authority. The process is supervised by systemd independently of the CLI connection. The storage daemon's privileges do not become the container's privileges.
3. On a failed start, Workspace stops any process it started and unwinds that attempt's mounts and leases. It does not delete pre-existing private layers or mount over them with an empty replacement. An error preparing the second volume is not a partial success for the first.
4. On normal exit or `down`, Workspace waits for verified exit before detaching and releasing the running leases. An idle reaper must not treat a registered, stopped container's retained layers as abandoned scratch.
5. On service restart, Workspace reconciles running units and retained attachments. It must not replace a mounted view underneath a running container. If recovery requires a different mount, Workspace defers the change until exit or stops the container in a controlled way before replacing it. Unexpected storage loss is reported against the affected container and volume.

The service records owner, container, volume and operation in lifecycle diagnostics. Record writes and cleanup must remain replayable after interruption. Repeated cleanup must not remove resources owned by another instance.

## 6. Git, operation, and release boundaries

- Git-backed volumes must support ordinary `git status`, staging and `git commit` at the mount target, including the repository's own configured `pre-commit` hook. The container must not get writable access to the volume's shared Git objects, another container's Git state, or the storage daemon's administrative socket. A folder that contains a `.git` file but cannot run Git does not meet the contract.
- Native bwrap parsing validates configuration, not authority. Workspace authorizes volume and container operations using caller identity. Untrusted agent code runs inside the container; it does not gain an operator interface merely by being in the container. The launch definition belongs to an authorized caller. Workspace must not execute arbitrary caller options as the storage-service UID.
- One installed Go entry point owns the user workflow. Internal snapshot, admission, cleanup and recovery operations remain where Workspace needs them; they are not a second product. Migration must be tested before removing the only code that can recover old user data.
- First-party implementation and automated tests are Go; remove obsolete Python and shell rather than porting them mechanically. Declarative YAML and systemd units and the upstream FUSE/bwrap dependencies are outside that language constraint. The installed binary, service definitions, examples and documentation must agree on the same interface.

## 7. Acceptance

| Scenario | Required observation |
|---|---|
| Two containers, two shared bases | Distinct private writes on **both** mounts; neither container sees the other's changes; a new attachment and the original source directories still show the base. |
| Stop, exit, restart | Stopping one container does not stop the other. Both layers reappear on restart. Natural exit also ends attachment leases. Manager errors cannot be mistaken for confirmed exit. |
| Failed start and concurrent start | A missing second volume or a native bwrap error leaves no live partial instance. A concurrent second `up` cannot take over the first instance's resources. Existing writes survive rollback. |
| Named cache | Two containers naming one cache, each with a fresh build directory and no local cache, reuse a priming build's result and miss for their own edits. After one is stopped, the other reuses a result only the stopped one stored. `cache create` refuses the control socket under every alias. |
| Native configuration | An actual bwrap configuration runs with equivalent native fields, repeated ordered options and literal arguments. Removing `volumes` changes no native setting. Malformed native fields are rejected by bwrap. |
| Git and hooks | `git status` operates on the private view. A successful project hook lets Git create the commit; a failing hook leaves `HEAD` unchanged. Neither requires a Workspace publication command. |
| Removal and recovery | `volume rm` refuses live and stopped references; explicit container removal releases the references. A service restart and cleanup pass do not erase retained data or break a running mount. A representative migration preserves staged, unstaged and untracked changes. |
| Installation | A disposable install runs the same `workspace` executable used in acceptance, without an old public runner or first-party Python or shell scripts. |

## 8. Decisions still open

- **Import detail:** the current prototype imports Git `HEAD` for every volume. Selecting a Git revision other than `HEAD` is not specified here.
- **Cache sharing across users:** the cache registry is per caller. Sharing one service between different uids needs a socket permission and authorization policy.
- **Volume updates:** no implicit refresh, rebase or live mount replacement is part of `up`. A future explicit update command needs a contract for existing private layers and conflicts.
- **Operation policy:** the exact operator authorization rules for native bwrap operations that touch host resources need a review. They belong to Workspace policy, not a fork of the bwrap format.
- **Migration and guarantees:** the current working tree has a prototype and does not yet satisfy the Git, removal, remount, installation, or Go-only acceptance criteria. Passing prototype tests does not close those items.
