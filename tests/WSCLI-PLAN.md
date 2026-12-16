# WSCLI front-end port plan

## Scope and oracle

This slice ports Go's user-facing `workspace` front end from
`cmd/workspace/main.go`, `internal/engine/workspace_command.go`, and
`internal/engine/project.go:client`.  The oracle is a freshly built Go
`cmd/workspace` binary, never an inferred C++ behavior.

Each implemented step adds a recording Unix control socket and a checked-in
Go-recorded golden.  For every listed client route, the test runs Go and
`wscore_client` with identical workspace arguments against fresh recorder
instances and compares exact control request bytes, stdout, stderr, and exit
status.  The recorder's socket is test-owned and is never `/run` or a real
service socket.  A non-client route has no control bytes; its golden records
that absence together with stdout, stderr, and exit status.

The current `wscore_client` is a control-call harness: its workspace invocation
is `wscore_client --program workspace -- <workspace args>`.  Its existing
`rewrite_client_argv` is not a completed front-end dispatcher.

## Go branch inventory and C++ status

1. **Empty argument vector** — **Ported and Go-recorded.** Go writes
   `workspaceUsage` to stderr and returns the `no workspace command given`
   usage error; the C++ front end matches the recorded stdout, stderr, exit,
   and absence of a control request.
2. **`-h`, `--help`, or `help`** — **Ported and Go-recorded.** Go writes only
   `workspaceUsage` to stdout, exits zero, and opens no control socket; C++
   matches the oracle.
3. **First-argument validation (`workspaceArg(args, 0)`)** — **Completed as an
   unreachable Go guard.** The empty-argument case covers it; C++ deliberately
   adds no separate mechanism.
4. **Root or changed-effective-UID refusal** — **Ported and Go-recorded.**
   `unshare -r` supplies an isolated effective root without changing the host;
   both front ends return Go's credential usage error before opening the
   recorder socket. No test-only product hook was added.
5. **Client words: `folder`, `status`, `explain`, `config`, `list`, `head`** —
   **Ported and Go-recorded.** The recorder covers each generic word and the
   distinct Go `folderClient` forms; matching includes exact request bytes,
   stdout, stderr, exit status, and descriptors.
6. **`service-logs`** — Go calls `client("logs", tail)`, preserving the
   container meaning of `logs`.  **Ported and Go-recorded**: the front end
   dispatches the alias before the generic relay; `service-logs` with a request
   id, project positional, and flags is byte-equal to Go's `logs` request.
7. **`sweep` with `-apply` before a `--` separator** — **Ported and
   Go-recorded.** C++ makes Go's local refusal and sends no request; the oracle
   includes both an ordinary `-apply` refusal and `-- -apply`, which relays.
8. **`sweep` without that refusal** — **Ported and Go-recorded.** C++ sends
   `sweep` and its tail unchanged.
9. **`agent`** — **Ported and Go-recorded.** Go calls the folder's agent channel
   client (`agentClient`, `internal/engine/folder_agent.go`), not the control
   socket: its own socket `$BUILD_SNAPSHOTTER_AGENT` (default `/run/agent.sock`),
   the `FlagSet("agent")` flag parse and usage errors, `sync | status | ls
   [-json] | explain KEY | undelete [PATH...]`, `explain` revision resolution
   through `git rev-parse --verify` with git's stderr passed through, the pack
   descriptor for `explain` and `sync` (an empty pack outside a repository, the
   folder's `clientDelivery` pack inside one), the daemon reply refusal line,
   the folder head file, and the relayed reply exit status. The golden records
   stdout, stderr, exit, the exact agent request frames and descriptor payloads
   for 24 cases, and the folder head file in the recording repository.
10. **`git`** — **Ported and Go-recorded.** Go calls `workspaceGitMain`
    (`internal/engine/workspace_git.go`): the manual `--git-root` scan (flag
    or `$WORKSPACE_GIT_ROOT`), `git ls` (`project` then `folder -op ls -json`,
    names sorted with attachment counts), `git rm` (name rule, existence,
    workspace-record scan for attached folders/containers, `down -project
    NAME -purge`), and `git create` (name/root/directory refusals, project
    file `version: 1` in `$XDG_RUNTIME_DIR/overlayfs-workspace`, removed after
    `clientUp` with `--source DIR --dir DIR`). The golden records stdout,
    stderr, exit, every control request and descriptor payload, and the
    on-disk state of the runtime/state/TMPDIR directories for 47 cases.
11. **`overlay`** — **Ported and Go-recorded.** Go calls `workspaceOverlayMain`
    (`internal/engine/workspace_overlay.go`): dispatch over `create NAME
    DIRECTORY`, `ls`, and `rm NAME`; the manual `--git-root` scan (flag or
    `$WORKSPACE_GIT_ROOT`); `overlay ls` (`project` then `project -project
    NAME` for each name, `kind=overlay` filtered and sorted, `folder -op ls
    -json` attachment counts); `overlay rm` (name rule, existence, workspace
    record scan for attached folders/containers, `down -project NAME -purge`
    with the daemon's owner refusal relayed); and `overlay create` (name/root/
    directory refusals, project file `version: 1` in
    `$XDG_RUNTIME_DIR/overlayfs-workspace`, a Go `archive/tar` `FormatPAX` walk
    of the directory streamed to an unnamed `$TMPDIR` file with its length and
    sha256 declared on `up -kind overlay -file-fd 3 -tar-fd 4 -tar-bytes N
    -tar-sha256 SUM`). The golden records stdout, stderr, exit, every control
    request and descriptor payload, and the on-disk state of the
    runtime/state/TMPDIR directories for 53 cases, including `-h` at each
    level, unsupported (fifo/socket) members, missing `TMPDIR`, blocked runtime
    directory, name rules at 48 and 49 characters, missing overlays, and the
    non-owner purge refusal of ruling R2.
12. **`up` with no `-name` before `--`** — **Ported and Go-recorded.** C++
    follows Go's separate `clientUp` route; the recorder compares the project
    source descriptor and the nested-module descriptors byte for byte.
13. **`up` with `-name` before `--`** — **Excluded local front-end command.**
    Go calls `workspaceUpArgs`; it is not server-dependent and this slice does
    not run or emulate the container runtime. The control client rejects this
    route locally, and its `-h` parse refusal is Go-recorded.
14. **`run-container`** — **Excluded local front-end command: container bridge requires its FIFO,
    workspace record, leases, and bwrap runtime.** Go calls
    `workspaceBridgeArgs`; no stand-in control socket can establish this local
    runtime behavior, and this slice must not start containers.
15. **`cache`** — **Done.** The C++ front end performs Go's local cache
    registration and removal; the recorded golden covers no-argument, help,
    create-help, and unknown-subcommand refusals without control traffic.
16. **`ps`** — **Ported and Go-recorded.** Go validates no tail and calls
    `workspacePs` (`internal/engine/workspace.go`): the sorted `<name>.json`
    records in the state directory, each one's unit queried with `systemctl
    --user show -p ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState`
    and shown as `down` unless `LoadState=loaded` (then `ActiveState`), the
    attachments joined as `git:target=folder` and caches as `cache:target`
    (`-` when none). The golden records stdout, stderr, exit, the exact argv of
    every systemctl call and the on-disk state for 13 cases: argument refusals,
    empty list, records in active/failed/inactive/partial/not-found states,
    unit and record errors, a file-named record and missing systemctl.
17. **`down`** — **Ported and Go-recorded.** Go requires one container name
    and calls `workspaceDown` (`internal/engine/workspace.go`): the container's
    record lock `<state>/NAME.lock` (`flock` LOCK_EX|LOCK_NB; refusal
    "another workspace up/down holds its lock"), the record lookup and "does
    not exist" refusal, `systemctl --user stop UNIT` followed by `show` (the
    stop is confirmed when `LoadState=not-found` or `ActiveState` is
    `inactive`/`failed` with `MainPID=0`, else Go's "cannot confirm unit ...
    stopped" line with the stop output and exit), the ignored `reset-failed`,
    `folder -op ls -json` and `folder -op unlease -id FOLDER -pid PID` for each
    attachment whose folder reply carries a lease, and the line `container
    NAME is down (unit UNIT STATE); uppers kept: FOLDER ...` (`gone` when
    ActiveState is empty). The golden records stdout, stderr, exit, every
    control request, the exact systemctl argv and the on-disk state for 25
    cases: argument and name refusals, busy lock, record/state errors, active,
    inactive, failed, sticky, stop-fail, error and unknown units, folder reply
    failures including malformed lease fields, another uid's record, and
    missing systemctl.
    The daemon `client()` positional rewrite remains covered separately below.
18. **`rm`** — **Ported and Go-recorded.** Go calls `workspaceRmArgs`
    (`internal/engine/workspace_rm.go`): `--discard`/`-discard` anywhere in
    argv, the one-name usage and unknown-flag refusals, the container name
    rule, the container lock, the record lookup and another uid's refusal,
    the unit state through `systemctl --user show` (active, activating,
    deactivating and reloading refused as running), the `folder -op ls -json`
    lease and shadow refusals, `--discard`, `systemctl --user reset-failed`,
    the `folder -op release -id FOLDER` calls in attachment order, the record
    removal and the line naming gits kept and folders deleted. The golden
    records stdout, stderr, exit, every control request, the scripted
    systemctl's exact argv and the disk state for 42 cases.
19. **`logs`** — **Ported and Go-recorded.** Go calls `workspaceLogsArgs`
    (`internal/engine/workspace_logs.go`): the argv and name rule refusals, the
    record lookup and another uid's refusal before opening its log, the log
    file `<runtime>/NAME.log` (content, empty, missing, unreadable), and the
    unit's systemd result lines queried with `systemctl --user show -p
    ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState`. The golden
    records stdout, stderr, exit, the scripted systemctl's exact argv, and the
    on-disk state for 26 cases, including log content above and below the
    `workspaceLogTail` 2000-byte limit (the `logs NAME` path prints the whole
    file; the tail belongs to `up`'s failure message).
20. **Unknown top-level word** — **Ported and Go-recorded.** Both programs
    return Go's usage error without opening a control socket.
21. **`client()` special routes: `folder` and `up`** — **Ported and
    Go-recorded.** `folderClient` cases are in item 5 and `clientUp`, including
    its descriptors, is in item 12; neither falls back to the generic relay.
22. **`client()` argv rewrites and generic relay** — **Ported and
    Go-recorded.** The recorder proves positive and refusal cases for
    `config` and `service-logs` (`down` is the ported local container command
    of item 17; `logs` is the ported local container command, item 19; under
    `--program workspace` they are handled before any rewrite, as Go also
    calls `workspaceDown` from `workspaceCommand`); all recorded request bytes
    are equal to Go.

## Port order

1. Add the recorder and Go goldens for all in-scope local refusal, help, and
   client-routing cases; prove the C++ baseline differs where an item says it
   is not equal.
2. Port common presentation and dispatch for help, empty, credential, unknown,
   client-word table, `service-logs`, and `sweep -apply` refusal.
3. Port and compare the wire paths for generic client words, `service-logs`,
   sweep plan, and the `client()` rewrite matrix.
4. Port `up` only after its Go recorder establishes the exact `clientUp` wire
   behavior; do not add a fallback for the container `-name` form.
5. Run `cpp/run-tests.sh -R 'Client|Workspace|ControlClient|Flag'` in release
   and testhooks configurations with
   `OVERLAYFS_PIPELINE_SCRATCH=/home/marcusmae/scratch/overlayfs-pipeline` and
   no `TMPDIR`, then commit each completed step.
