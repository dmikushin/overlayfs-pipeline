# Workspace: functional specification

**Status:** target contract, not a description of the current implementation. Each section states what the target requires; where a row says **today**, that is what the current code does, so a reader can tell the contract from the state. The final section lists the decisions still open.

## 1. Purpose

Workspace gives each developer or agent a native bubblewrap container with its own writable view of one or more named attachments. Two containers can use the same attachment without seeing each other's writes. A user edits, builds, tests and commits in the same container; there is no separate build mode and no worktree mode.

`workspaced` owns the bases and the storage: it runs as its own system user (like dockerd) and keeps read-only base layers plus one private writable layer per attachment. `workspace` owns the user's workflow: it creates bases, registers caches, starts and stops containers, and runs them natively under the caller's uid. Bubblewrap owns the container configuration and execution. Git owns commits, hooks, remotes and publication. Workspace does not run project builds, judge commits, or publish them.

## 2. Objects and ownership

| Object | Meaning | Lifetime |
|---|---|---|
| Base | A named, service-owned, read-only source layer for an attachment. Kind `overlay`: made from an arbitrary directory. Kind `git`: made from a Git checkout, its version being the published commit. It is not a running container and not a live bind to the source directory. | From `create` until explicit removal. Refused while a retained container attachment references it. |
| Container | A named instance owned by a caller. One native bwrap definition and zero or more named attachments. The same name under a different owner is a different container. | From the first successful `up` until explicit removal. The running process can exit without deleting the instance. |
| Attachment | A base or cache name and an absolute target in one container, with that container's own writable layer. Writes, deletions and build outputs affect only that layer. | Survives process exit, `down`, and the next `up` of the same instance. Removal is a separate, explicit act. |
| Running process | One bwrap instance per running named container. `workspace` attaches the layers before the command runs and detaches them after it exits. | Starts on `up`; ends on command exit or `down`. A base has no process of its own. |

Persistent means independent of the container process, not independent of the storage backend. **`overlay` durability:** the writable layer lives in the service's store; today that store may be tmpfs, and nothing copies an `overlay` layer elsewhere. A reboot or store loss therefore loses an `overlay` attachment's work, and the service must say so in `ps` and `status` rather than recreate an empty layer as if it were the original. Durability arrives only when fuse-overlayfs can take a consistent snapshot of a running upper and restore it; until then this is a stated limitation of the `overlay` kind, not a missing feature to be improvised in Go (a tar of a live upper is not a substitute: it is not point-in-time, it does not carry sockets, a truncated archive is indistinguishable from a complete one, and a restore without `--xattrs` silently drops extended attributes and setuid/setgid bits). A `git` attachment's writable layer still holds the user's work, and its base is durable (the canonical repository is on disk).

### Attachment kinds

**`overlay`** -- a read-only base made from any directory the caller can read, plus a private writable layer per container. The base is transferred as a tar stream from the client (the service never opens an arbitrary host path on a client's word) and is durable on the service's disk, so a base survives a store loss; the work inside an attachment does not, as stated above.

**`git`** -- extends `overlay`: the same layering over a Git source. The Git commit is the base's version; the Git-only machinery (the checkout seed, ancestor layering, the canonical repository and published line, submodule mirrors) belongs to this kind. Source edits and local commits are user work in the private layer; the service never discards them to refresh a build. Shared Git objects are read-only; the private Git state lives in the container's layer. Submodule content is part of the base, delivered by the service from its own mirrors (created from what the client sends, never by fetching from URLs in `.gitmodules`).

**`cache`** -- not a base and not a layer. It is a Unix socket of a shared cache service that the operator runs outside Workspace, for example a Redis-compatible server listening only on that socket. `workspace cache create NAME SOCKET` registers an **operator-approved** endpoint; registering a socket is the operator's statement that every container naming it may use that service. Workspace refuses the storage service's control socket (the configured `$BUILD_SNAPSHOTTER_CONTROL` and the default `/run/overlayfs-pipeline/control.sock`), also through a symlink, `..`, a hard link or a bind of the same socket, and otherwise does not judge what a socket serves.

| Aspect | Named cache |
|---|---|
| Endpoint | Only the recorded socket, bound at the declared target. The bind is read-only only in that the container cannot replace the target: connecting to a socket ignores a read-only mount, so it does **not** restrict what a client sends. The service's directory, database files and TCP ports are not exposed; containers keep their own network namespace. |
| Trust | All containers naming one cache, under the caller's uid, form one writable trust domain: each can store, overwrite or delete what the service lets its clients touch, and so poison another container's results. Workspace adds no isolation between them; the service's own access control is the only limit. |
| Lifetime | Owned by the operator. Workspace does not start, stop, configure or clear the service. `down` of one container leaves the service to the others; `cache rm` forgets the name only. |
| Consumer | The compiler launcher, configured by native environment fields. Workspace does not invoke the launcher or the build system. |
| Failure | A missing name, a path that is no longer the registered socket (another inode) or a control socket fails `up` before the payload starts. The check and the bind are separate steps, so a swap between them by the same uid is not detected. |

The [two-volume example](examples/hello-two-volumes/README.md) uses a disposable server, the launcher's remote-only mode and its Redis storage helper, with a fresh `/tmp/build` in each container, so a reused result can only come from the shared service.

## 3. Container file

A document defines one container. Workspace consumes **only** `overlays`, `gits` and `caches`. It passes all other fields to the native bwrap configuration API. There is no Workspace wrapper section and no Workspace copy of the bwrap option list, defaults, or validators. `up` validates the document with `bwrap --check FILE` before it reserves anything (a native field error is bwrap's; a missing base is Workspace's).

```yaml
from: host
overlays:
  - name: data
    target: /work/data
gits:
  - name: src
    target: /work/src
caches:
  - name: cc
    target: /run/cache/redis.sock
options:
  - ro-bind: [/usr, /usr]
  - ro-bind-try: [/lib64, /lib64]
  - proc: [/proc]
  - dev: [/dev]
command: [/usr/bin/sleep, infinity]
```

This example illustrates the format; the exact runtime mounts needed for an executable depend on the host or image. `command` is the native literal argument vector, not shell text. Other native fields, including `writable`, retain bwrap semantics; `writable` describes the image root, not an attachment. Workspace preserves the order and repetition of native operations and the text of scalar arguments.

`overlays`, `gits` and `caches`, when present, are lists of `{name, target}` entries. Names must refer to existing bases (of the right kind) or registered caches. Targets must be canonical absolute container paths other than `/`. Workspace rejects duplicate names, duplicate or nested targets, and overlaps between the three lists or with its own managed mounts (including the read-only bind of a `git` base's shared objects). It must not silently replace a native operation to resolve a conflict.

**bubblewrap.** The release ships `bin/bwrap`, built from the bubblewrap fork `third_party/bubblewrap` at the commit the tree records, which has `bwrap --check`. `workspace up --bwrap BIN` or `$BWRAP_BIN` selects another binary; the default is the release's `bin/bwrap`.

## 4. Commands

Two programs, one release. **`workspace`** runs as the caller; **`workspaced`** runs as the service user. The table says which commands exist **today** and what the target calls them.

| Command (target) | Today | Contract |
|---|---|---|
| `workspace overlay create NAME DIRECTORY` | absent -- there is no `overlay` base today | Create version 1 of an `overlay` base from the caller's directory: the client streams a tar of it (regular files, directories, symlinks, modes, mtimes; no special files except as the tar allows), the service unpacks it into a fresh base layer and keeps the received tar durably. A duplicate name does not overwrite an existing base. |
| `workspace overlay update NAME DIRECTORY` | absent | Create version N+1 of an `overlay` base. Containers keep the version they were created on; new attachments get N+1. There is no rebase of an existing attachment. |
| `workspace overlay ls` / `workspace overlay rm NAME` | absent | List bases of the kind with their version and container count; remove one that no retained container references. |
| `workspace git create NAME DIRECTORY` | `workspace volume create [--volume-root DIR] NAME DIRECTORY` (renamed in the target) | Create a `git` base from the checkout in the explicit host directory (`.` is valid): the client packs the objects, the service makes the canonical repository and uses the checked-out commit as the published line. No container launch. A duplicate name does not overwrite an existing base. |
| `workspace git update NAME DIRECTORY` | `workspace up -f FILE --source DIR` on an existing base | Move the published line forward; only a fast-forward is accepted. Existing attachments keep their version. |
| `workspace git ls` / `workspace git rm NAME` | absent | As for `overlay`. |
| `workspace cache create NAME SOCKET` | exists | Register an operator-approved Unix socket under NAME, recording its resolved path and inode. Refuse a path that is not a socket, the storage service's control socket under any path, and a duplicate name. |
| `workspace cache rm NAME` | exists | Forget the name. The service and its socket are untouched. |
| `workspace up -f FILE --name NAME [--bwrap BIN]` | exists; its file still says `volumes:` | Create or restart the caller's named container. Resolve attachments from `FILE`, never from flags. Reuse existing private layers. Refuse a second running instance of the same name. Report startup failure as failure, not merely successful submission to systemd. |
| `workspace down NAME` | exists | Stop the named container, confirm the process exited, then detach its mounts. Keep private layers. Repeating it for a stopped container succeeds without changing data. If exit cannot be confirmed, do not detach. |
| `workspace rm NAME [--discard]` | absent | Remove a stopped container and its attachment records, not the bases. Refuse a running container; refuse to delete retained user changes unless the caller explicitly asks for discard. |
| `workspace ps` | exists | Show the caller's containers: name, state, attachments, and last exit result when known. Distinguish stopped, failed and unknown; a failed systemd query is not evidence that a container stopped. For an `overlay` attachment, state that its layer is not durable today (section 2). |
| `workspace logs NAME` | absent | Show stdout/stderr and the recorded exit result for the container, subject to ownership checks. |
| `workspace --help`, `-version` | exists (`-version` prints the release) | Usage and version. `workspaced -version` prints the same release identity: both programs are built from one engine (`internal/engine`), each entry point passing its own name. |
| `workspaced` commands: `daemon`, `init`, `serve`, `handover`, `check-state`, `check-quota-mount`, `sweep` (plan and `-apply`), `remove`, `archive`, `restore`, `pin`, `pause`, `resume`, `generation`, `journal-points`, `status`, `list`, `head`, `explain`, `logs` | exists: `workspaced` (`cmd/workspaced`, engine in `internal/engine`), run as the service user with `-config` | Operator and daemon surface. Run as the service user with `-config FILE`; a client without `-config` reaches the daemon through the control socket for the allowed, non-destructive subset. |
| `workspaced down -purge NAME`, `up`, `ps`, `config`, `project` | exists (`workspaced ...`) | Daemon-side halves of base lifecycle; `down -purge` is operator-only and deletes the base. |
| folder commands: `folder create/ls/status/release/lease/unlease/rechain` and the sandbox-side `agent` channel | today as such | Agent folders over a base (see section 6). `folder adopt-worktree` and `folder adopt` (the import of an old-mode worktree) are **removed in the target**; they still exist in the engine (`folder_adopt.go`, `folder_adopt_worktree.go`), and the release that meets this contract deletes them. `folder status`/`rechain` are operator commands. |
| hidden internals: `run-container` (formerly `bridge`), `request-supervisor`, `mount-worker`, `mount-worker-wait`, `fork-mount-helper`, `build-exec-gate`, `fs-read`, `audit-append`, `folder-mount`, `folder-job`, `restore-runtime`, `run` | today as such | Not a user or operator interface. The per-container unit process runs as the caller inside the caller's systemd user manager (`systemd-run --user`), never as the service user. |

Today `workspaced` and `workspace` are already two programs built from one engine (`internal/engine`), each entry point passing its name; the binary a caller installed it as no longer decides what it does. Nothing yet implements `overlay` bases, versions, `ls`/`rm`, `workspace rm`, `workspace logs` or the `overlays:`/`gits:` keys; those rows are the contract to implement, not a description of `main`.

For a retained container, `up` must not silently replace or discard an attachment when the file changes. The contract rejects a changed attachment set or a changed target until the user has explicitly dealt with the old layer. A different command or native option does not create a second writable layer.

## 5. Start, stop, and recovery

1. `workspace` validates the native definition (through `bwrap --check`) and every attachment reference. `workspaced` reserves the container identity and protects all referenced layers before the payload starts. Concurrent starts of the same owner/name cannot both win.
2. `workspace` mounts every private view at its declared target and starts bwrap under the caller's authority in the caller's systemd user manager. The process is supervised independently of the CLI connection. The daemon's privileges do not become the container's privileges.
3. On a failed start, Workspace stops any process it started and unwinds that attempt's mounts and leases. It does not delete pre-existing private layers or mount over them with an empty replacement. An error preparing the second attachment is not a partial success for the first.
4. On normal exit or `down`, Workspace waits for verified exit before detaching and releasing the running leases. An idle reaper must not treat a registered, stopped container's retained layers as abandoned scratch.
5. On a service restart, Workspace reconciles running units and retained attachments. It must not replace a mounted view underneath a running container. If recovery requires a different mount, it defers the change until exit or stops the container in a controlled way first. Unexpected storage loss is reported against the affected container and base.

The service records owner, container, attachment and operation in lifecycle diagnostics. Record writes and cleanup must remain replayable after interruption. Repeated cleanup must not remove resources owned by another instance.

**Store loss.** The store may be tmpfs. On a lost store, `workspaced` detects the loss (the store's identity changed or is gone) and reports what it loses instead of silently recreating it: a `git` base is re-seeded from its canonical repository, and an `overlay` base from the tar the service received; the work in any attachment's writable layer is lost (an `overlay` attachment's work has no other copy until fuse-overlayfs can snapshot a running upper, a `git` attachment's layer likewise lives only in the store); an overlay folder is marked lost with that reason and is not recreated empty. Every loss is recorded and shown by `status`.

**No migration.** This release has one state format. A state directory or record of an older format is refused, naming the format it found; there is no conversion, no compatibility path and no import of any previous state. Starting the service on an empty state directory is the normal first start.

## 6. Git, operation, and release boundaries

- A `git` attachment must support ordinary `git status`, staging and `git commit` at the mount target, including the repository's own configured `pre-commit` hook. The container must not get writable access to the base's shared Git objects, another container's Git state, or the daemon's control socket. A folder that contains a `.git` file but cannot run Git does not meet the contract.
- Native bwrap parsing validates configuration, not authority. Workspace authorizes base, cache and container operations using caller identity. Untrusted agent code runs inside the container; it does not gain an operator interface merely by being in the container. The launch definition belongs to an authorized caller. Workspace must not execute arbitrary caller options as the service user.
- One installed release provides both programs. Internal snapshot, admission, cleanup and recovery operations remain inside `workspaced`; they are not a second product.
- First-party implementation and automated tests are Go; obsolete Python and shell are removed rather than ported. Declarative YAML, systemd units and the upstream FUSE and bwrap dependencies are outside that language constraint. The installed programs, service definitions, examples and documentation must agree on the same interface.
- **Agent folders** (the sandbox side of a base, with FUSE overlays, leases and the sandbox-side `agent` channel) remain part of the product: an `overlay` or `git` base can be presented to an agent as a folder, and the same attachment rules apply to its private layer.

## 7. Acceptance

| Scenario | Required observation |
|---|---|
| Two containers, two shared bases (one `overlay`, one `git`) | Distinct private writes on **both** mounts; neither container sees the other's changes; a new attachment and the original source directories still show the base. |
| `overlay` base | Version 1 from a directory; a file, a symlink, a mode and an xattr created inside a container's attachment reappear after a container restart; `update` gives a new container the new version while an old container keeps the old; removing the container leaves the base. |
| `git` base | `create` imports HEAD; `update` accepts a fast-forward and refuses anything else; submodules appear at their targets without network. |
| Stop, exit, restart | Stopping one container does not stop the other. Both layers reappear on restart. Natural exit also ends attachment leases. Manager errors cannot be mistaken for confirmed exit. |
| Failed start and concurrent start | A missing second base or a native bwrap error leaves no live partial instance. A concurrent second `up` cannot take over the first instance's resources. Existing writes survive rollback. |
| Named cache | Two containers naming one cache, each with a fresh build directory and no local cache, reuse a priming build's result and miss for their own edits. After one is stopped, the other reuses a result only the stopped one stored. `cache create` refuses the control socket under every alias. |
| Native configuration | An actual bwrap configuration runs with equivalent native fields, repeated ordered options and literal arguments. Removing `overlays` changes no native setting. Malformed native fields are rejected by bwrap. |
| Git and hooks | `git status` operates on the private view. A successful project hook lets Git create the commit; a failing hook leaves `HEAD` unchanged. Neither requires a Workspace publication command. |
| Removal and recovery | `overlay rm`/`git rm` refuse live and stopped references; explicit container removal releases the references. A service restart and cleanup pass do not erase retained data or break a running mount. A store loss with an `overlay` base re-seeds the base from its received tar and reports the attachment's work as lost. |
| No migration | A state directory in an older format is refused by name; no command converts it; deleting it and starting empty is the documented path. |
| Installation | A disposable install ships the two programs `workspaced` and `workspace` (one engine), `bin/fuse-overlayfs`, `bin/bwrap` and the release's manifest; it contains no first-party Python or shell command, and the acceptance runs the same programs. |

## 8. Settled requirements and open decisions

**Settled** -- these are requirements, not choices; a release that differs from them does not meet this contract:

- **Two programs.** `workspaced` (daemon, service user) and `workspace` (user and operator, caller), built from one engine; a release's `install.sh` installs both.
- **One package.** The engine is one Go package with overlay and git separated by types and files, not by packages.
- **Base transfer by client stream.** An `overlay` base is streamed to the service as a tar by the client; the service never opens an arbitrary host path on a client's word.
- **No rebase.** A container keeps the base version it was created on; an `update` reaches only new attachments; moving an existing container means removing it and creating it again.
- **Container-file keys.** `overlays:`, `gits:`, `caches:`, each a list of `{name, target}`.
- **`rm` of a base** is refused while any folder record references it, naming the folder and its container; checking container records alone misses folders created outside a container.
- **Overlay folder hygiene.** An overlay folder's trash classifier names a service-owned, non-existent git directory (a client `.git` in the upper must not make entries evictable); a folder tick dispatches on the base kind before it can mark an overlay folder lost; the folder stamp of an overlay folder reads only its upper.

**Open**:

- **Import detail for `git` bases:** only the checked-out HEAD is imported; selecting another revision is not specified.
- **Cache sharing across users:** the cache registry is per caller; sharing one service between uids needs a socket permission and authorization policy.
- **Operator authorization** for native bwrap operations that touch host resources; this is Workspace policy, not a fork of the bwrap format.
- **Container records:** they carry their attachment kind (today's record field `json:"volume"` becomes `json:"git"` in the rename); with no migration (section 5), a record of the old shape is refused by name, like any other old record.
