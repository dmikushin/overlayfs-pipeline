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
4. **Root or changed-effective-UID refusal** — **SKIPPED: no permitted
   privilege-changing test process is available.** Go returns its credential
   usage error after help and before dispatch without a connection. `setpriv`
   cannot change this user's supplementary groups here (`setgroups: Operation
   not permitted`); no test-only product hook was added.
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
9. **`agent`** — **SKIPPED: separate agent transport.** Go calls the separate
   agent socket client, not the control socket.  This slice excludes that
   transport, and routing it to the control recorder would invent a Go-absent
   mechanism.
10. **`git`** — **SKIPPED: local git subcommands need workspace state and
    source import, not a control-client route.** Go calls `workspaceGitMain`;
    this slice records only front-end control transport and excludes git
    subcommands.
11. **`overlay`** — **SKIPPED: local overlay subcommands create and transmit
    a tar source descriptor.** Go calls `workspaceOverlayMain`; this slice does
    not add container/base creation beyond the existing tar writer and therefore
    excludes overlay subcommands.
12. **`up` with no `-name` before `--`** — **Ported and Go-recorded.** C++
    follows Go's separate `clientUp` route; the recorder compares the project
    source descriptor and the nested-module descriptors byte for byte.
13. **`up` with `-name` before `--`** — **SKIPPED: this is the local container
    creation command.** Go calls `workspaceUpArgs`; this slice does not run or
    emulate container commands.
14. **`run-container`** — **SKIPPED: container bridge requires its FIFO,
    workspace record, leases, and bwrap runtime.** Go calls
    `workspaceBridgeArgs`; no stand-in control socket can establish this local
    runtime behavior, and this slice must not start containers.
15. **`cache`** — **SKIPPED: local cache registration.** Go parses `create`
    and `rm` locally; the existing C++ local implementation is outside this
    front-end control-routing slice and is not accepted by it.
16. **`ps`** — **SKIPPED: local container listing.** Go validates no tail and
    calls `workspacePs`; this slice excludes container commands.
17. **`down`** — **SKIPPED: local container stop.** Go requires one container
    name and calls `workspaceDown`; this slice excludes container commands.
    The daemon `client()` positional rewrite remains covered separately below.
18. **`rm`** — **SKIPPED: container removal requires workspace record,
    systemd unit state, and folder release operations.** Go calls
    `workspaceRmArgs`; this slice does not run or emulate container lifecycle
    commands.
19. **`logs`** — Go calls `workspaceLogsArgs`.  This slice excludes container
    commands; it must remain distinct from the in-scope `service-logs` alias:
    **out of scope here**.
20. **Unknown top-level word** — Go returns `unknown workspace command %q` as a
    usage error without a socket.  C++ forwards unknown words to the harness:
    **not ported**.  Port and record.
21. **`client()` special routes: `folder` and `up`** — Go routes these to
    `folderClient` and `clientUp`, not the generic relay.  `folder` is covered
    by item 5; `up` needs the item-12 Go recording before implementation.
    Their C++ front-end dispatch is **not ported**.
22. **`client()` argv rewrites and generic relay** — Go rewrites each non-flag
    positional for `down`, `config`, and `logs` to `-project VALUE`, except a
    lowercase 12-hex `logs` request id, then sends `[command, rewritten...]`;
    all other words send `[command, args...]`.  C++ implements the rewrite
    helper from `92c7b9ce`, but has no Go-recorded wire comparison, so its
    status is **partially ported, unverified**.  Record positive and negative
    rewrite cases, then accept only byte equality.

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
