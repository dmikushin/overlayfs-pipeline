# WSSIGNAL: process-wide cancellation of the Go workspace program

## Scope and oracle

This slice ports Go's process-wide cancellation context to the C++ `workspace`
client (`cpp/client_main.cpp`, `cpp/core/control_client.cpp`). Go's reference is
`internal/engine/main.go`, `internal/engine/workspace_command.go`,
`internal/engine/project.go:client`, `internal/engine/folder.go:folderClient`,
`internal/engine/daemon.go:callRequestReply`, and the per-route context
propagation named below. The oracle is the Go `cmd/workspace` binary recorded by
`tests/wscli_record.py --record`; no expected value is inferred from C++ or from
reading Go alone.

The PORTMAP "Known open gaps" item 2 states the gap: SIGINT/SIGTERM cancellation
is installed only for `run-container` (`cpp/client_main.cpp:3348-3355`) and
`up -name` (`cpp/client_main.cpp:4409-4422`), while Go's `Main` installs one
`signal.NotifyContext` for every workspace route. A cancelled context ends the
in-flight control call and the command reports Go's `cancelled` line and exit.

## Go: the one context and where it reaches

- **Installed once, for the whole program**: `main.go:113-114`
  `ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)`;
  `defer stop()`. SIGPIPE is separately notified into a throwaway channel at
  `main.go:119`.
- **Dispatch**: `main.go:120-137` calls `dispatch(ctx, args)`. When `run`
  returns a non-nil error:
  - `main.go:125` `code := exitCode(err)`;
  - `main.go:128` an error that is `exitStatus` (a daemon reply exit) or already
    logged exits silently with that status;
  - `main.go:129-132` when `ctx.Err() != nil` (and the error is not an
    `exitStatus`): `logger.Info("cancelled", "after", err.Error(), "exit", code)`;
  - `main.go:133-134` otherwise: `logger.Error(err.Error(), "exit", code)`.
  The logger's attributes come from the last `setupLogging`: `dispatch` sets
  `op="workspace"` for `workspace` (`main.go:222`), and
  `workspaceCommand` re-runs `setupLogging(nil, args[0])` for `folder`, `up`
  (project form), `sweep`, `status`, `explain`, `config`, `list`, `head`,
  `agent` (`workspace_command.go:61-89`), and `op="logs"` for `service-logs`
  (`workspace_command.go:66-70`). The container's `logs`, `ps`, `down`, `rm`
  (`workspace_command.go:130-147`) do not re-run it, so their `op` stays
  `workspace`. `git` and `overlay` also keep `op=workspace`.
  `setupLogging` fills the attributes (`ops.go:82-152`): `component`, `op`,
  `request`, `invocation`, `pid`; `Main` appends `after` and `exit`.
- **Control call**: `call` (`daemon.go:1564-1566`) -> `callRequest`
  (`daemon.go:1568-1571`) -> `callRequestReply` (`daemon.go:1574-1610`). Line
  `1599` registers `context.AfterFunc(ctx, func() { conn.Close() })`; after
  `ReadBytes('\n')` returns, `daemon.go:1602-1604` returns `ctx.Err()` when it
  is non-nil (`context.Canceled`, text `context canceled`). Closing the
  connection is the daemon's hangup. `relay` (`project.go:711-717`) returns the
  error unchanged; `capture` (`project.go:719-735`) returns it unchanged.
  `client` (`project.go:688-709`) routes `folder` -> `folderClient(ctx, ...)`,
  `up` -> `clientUp(ctx, ...)`, `down`/`config`/`logs` -> `relay`, everything
  else -> `relay`. So every client-word request is cancellable at the control
  call, and an interrupted call ends in `Main`'s `cancelled` line with exit 1.
- **Routes**:
  - `folder`: `folderClient` (`folder.go:310-398`) relays
    `release`/`lease`/`unlease`/`ls`/`status` (`folder.go:366`) and `rechain`
    (`folder.go:382`); `create --base` resolves the project and packs through
    `candidateStreams(ctx,...)` (`folder.go:387` ->
    `project.go:1116-1117`, which uses `capture(ctx,...)`) and then relays
    (`folder.go:397`). Local git commands (`folder.go:371`, `project.go:1130-1160`
    `gitOutput`) use `sessionCommand`, not the context: they are not cancelled,
    only the control call is.
  - `up` project form: `clientUp` (`project.go:857-905`) opens the file and,
    without `--source`, relays `up -file-fd 3` (`project.go:881`); with
    `--source` the local `gitOutput`/`prepareStreams` pack (`project.go:883-889`)
    does not read ctx, then `call(ctx, ...)` (`project.go:891`) does.
  - `sweep`, `status`, `explain`, `config`, `list`, `head`, `service-logs`:
    generic `relay(ctx, ...)` (`workspace_command.go:61-78`,
    `project.go:694-708`).
  - `agent`: `agentClient` (`folder_agent.go:691-746`) passes ctx to
    `callRequestReply` (`folder_agent.go:733`); its local `clientDelivery`
    (`folder_agent.go:759+`, `gitOutput`) does not read ctx.
  - `git`/`overlay`: `workspaceGitMain` (`workspace_git.go:31-64`) and
    `workspaceOverlayMain` (`workspace_overlay.go:31-43`) pass ctx to
    `workspaceCall` (`workspace_call.go:14-21` -> `call(ctx, ...)`) for their
    control requests and to `clientUp`/`clientOverlayUp`
    (`workspace_overlay.go:193-222`). The overlay tar walk
    `workspaceOverlayTar` (`workspace_overlay.go:108-176`) takes no context and
    checks none in `filepath.WalkDir` (`:115`): a stop during the walk is seen
    only by the following `clientOverlayUp` control call. `candidateStreams`
    and `prepared` (`project.go:1055+`) likewise spool without ctx.
  - `ps`/`down`/`rm`/`logs` (local container words): every call takes ctx
    (`workspace.go:371`, `:420`; `workspace_rm.go:21`; `workspace_logs.go:51`).
    Their control requests go through `workspaceService`/`workspaceFolders`/
    `workspaceCall(ctx,...)` (`workspace.go:490-529`). Their `systemctl` goes
    through `workspaceUserTool` (`workspace_unit.go:72-105`), whose line `89`
    uses `sessionCommand` (no ctx kill): it waits for the child, then returns
    `ctx.Err()` at `:93-95`. `workspacePs`/`workspaceLogs`/`workspaceRm` return
    that error to `Main`, which emits the `cancelled` line with `op=workspace`.
    `down`'s initial `workspaceStopUnit` error is returned directly; a cancel
    after `stop` is seen by the later `workspaceFolders` control call.
  - `up -name` and `run-container`: `workspaceUp`/`workspaceWaitReady`/
    `workspaceReleaseGo`/`workspaceUnwind` (`workspace_up.go:336-558,589-616`)
    and `workspaceBridge` (`workspace_bridge.go:55-102`) pass ctx to
    `workspaceExec` (`workspace_up.go:295-306`, `sessionCommandContext`) and
    every control call. `workspaceRunSandbox` (`workspace_bridge.go:381-440`)
    additionally ignores SIGINT and forwards SIGTERM/SIGHUP to bwrap; line
    `422-425` stops the sandbox from `<-ctx.Done()`. The lease release unlease
    deliberately uses `context.Background()` (`workspace_bridge.go:221`), not
    ctx.
  - Daemon-side helpers: `workspaceUserTool` as above; `folderJob`
    (`folder.go:989-1055`) and `cancelFolderJobOnSignal`
    (`folder.go:1768-1801`) are service/`folder-job` paths, not the `workspace`
    client.

## C++ status (grep of `cpp/client_main.cpp`)

- `bridge_cancel_requested` (`:93-94`): set by `bridge_cancel_handler` (`:2479-2480`)
  and by `bridge_signal_handler` for SIGTERM (`:3088-3094`); read by
  `workspace_wait_go` (`:2559`), the lease-renewal wait (`:2664`),
  `workspace_run_sandbox` (`:3169-3174`), `run-container` (`:3353,3358,3362`)
  and `up-name` (`:4415,4424`).
- `bridge_control_cancellable` (`:98`): default `false`; set `true` around the
  whole bridge in `workspace_run_container_command` (`:3356`), `false` at
  `:3358`; exchanged `false` around `workspace_release_folder`'s unlease
  (`:2681-2695`). `bridge_control_cancelled()` (`:100-102`).
- `command_cancel_installed` (`:107`): set `true` only around `workspace_up`
  (`:4418`), `false` at `:4420`; `command_cancel_requested()` (`:109-111`).
- `control_call_cancelled()` (`:116-117`): `bridge_control_cancelled() ||
  command_cancel_requested()`. Passed as `request.cancelled` only in
  `workspace_call` (`:373`), which covers `workspaceService` (`:404-415`) and
  `workspace_call` users inside up-name/bridge.
- Signal installation: `workspace_run_container_command` (`:3348-3355`) and
  `workspace_up_name_command` (`:4409-4422`) each install `bridge_cancel_handler`
  for SIGINT/SIGTERM and restore the old handlers; `workspace_run_sandbox`
  installs SIGINT ignore + SIGTERM/SIGHUP `bridge_signal_handler`
  (`:3112-3128`). **No handler is installed for the other client routes.**
- Control calls in `cpp/client_main.cpp`:
  - `workspace_call` (`:374`) passes `&control_call_cancelled`;
  - `workspace_git_create` (`:1150`), `client_overlay_up` (`:1579`), the
    `folder create --base` nested `project` call (`:4511`) and `main`'s final
    `ws::control::call(request)` (`:4683`) do **not** set `request.cancelled`;
  - `cpp/core/agent_client.cpp:414` does **not** set `call.cancelled`.
  `ws::control::call` (`cpp/core/control_client.cpp:203-365`) already closes
  the socket and returns `out.error = "context canceled"` when the predicate
  fires (`:209-211`, `:315-316`, `:362-363`).
- `report_workspace_cancelled` (`:3320-3329`) always writes `op=workspace`;
  used by `run-container` (`:3363`) and `up-name` (`:4425`).
- `workspace_systemctl` (`:1740-1800`) checks `command_cancel_requested()`
  (`:1758,1764,1793`) and kills the child on cancel; Go's `workspaceUserTool`
  (`workspace_unit.go:89-95`) uses `sessionCommand`, so Go does not kill the
  child and only returns `ctx.Err()` after it exits (port parity note for the
  local-container step; existing up-name tests are recorded against Go with
  stand-ins that exit quickly).
- `workspace_exec` (`:3781-3815+`) checks `command_cancel_requested()` at
  `:3783,3803`, and `workspace_release_go` (`:4068-4118`)/`workspace_wait_ready` (`:4123-4155`) check it at
  `:4111,4115,4144,4148`; these are the existing `up-name` paths.
- `main`'s final call (`:4683-4693`) prints `out.error` plainly for
  `!replied` and returns 1; it never prints the Go `cancelled` info line.
  `workspace_frontend` (`:4434-4597`) maps `service-logs` to argv `logs`
  (`:4437-4438`), `sweep` refusal (`:4439-4444`), `folder`
  (`:4445-4564`), `up` project form via `prepare_client_up` (`:4565-4574`), and
  lets `status/explain/config/list/head` fall through to `rewrite_client_argv`
  (`:4591-4596`).

## Fixes needed and Go-recorded proof

### Step 1 (this slice): process-wide context and the control-client routes

1. **One process-wide handler in `main`**
   - Go: `main.go:113-114`, `main.go:129-132`; op attributes from
     `workspace_command.go:61-89` and `ops.go:82-152`.
   - C++: two per-command installs (`:3348-3355`, `:4409-4422`), gated flags
     (`:98-117`), and `op=workspace` hardcoded in
     `report_workspace_cancelled` (`:3320-3329`).
   - Fix: install one SIGINT/SIGTERM handler once in `main` setting a single
     process-wide flag; make `command_cancel_requested()` read that flag and
     `control_call_cancelled()` be the flag gated by the bridge's
     background-release toggle (Go's `context.Background()` unlease,
     `workspace_bridge.go:221`); remove the per-command sigaction blocks and
     `command_cancel_installed`/`bridge_control_cancelled`; add an `op`
     parameter to `report_workspace_cancelled` (default `workspace`) and pass
     the route word (`folder`, `up`, `sweep`, `logs` for `service-logs`, etc.).
   - Go-recorded cases: existing `rc-cancel-sigterm`, `rc-cancel-handshake`,
     `rc-cancel-lease`, `rc-cancel-ls`, `up-name-cancel-create`,
     `up-name-cancel-ls`, `up-name-cancel-release-go`,
     `up-name-cancel-wait-ready`, `up-name-sigterm-midrun-exec/fork/check` prove
     the two existing handlers and must stay equal. New recorded cases:
     `cancel-folder-lease-sigterm` (SIGTERM during a gated
     `workspace folder lease` reply) and `cancel-up-control-sigterm` (SIGTERM
     during the gated `workspace up -f project.yml` control call).
2. **Route the predicate into the control call and print the cancelled line**
   - Go: `daemon.go:1574-1607` (AfterFunc close, `ctx.Err()`), `project.go:688-717`
     (`client`/`relay`), `folder.go:310-398` (`folderClient`, `create --base`
     through `candidateStreams`/`capture`), `project.go:857-905` (`clientUp`),
     `workspace_command.go:61-78` (`sweep`, `service-logs`, generic words).
   - Fix: in `main`, set `request.cancelled = &control_call_cancelled` before
     the final call; when `!out.replied` and cancellation is active, write the
     Go `cancelled` line (`after="context canceled"`, `exit=1`, route `op`) and
     return 1. In the `folder create --base` nested `project` call
     (`:4511`), set `project_request.cancelled = &control_call_cancelled` and
     on cancellation report the `cancelled` line with `op=folder`, exit 1.
     Leave local git/tar work without checks, as Go does.
   - Go-recorded cases: `cancel-folder-lease-sigterm` (relay path and
     `folder` op) and `cancel-up-control-sigterm` (`clientUp` project form and
     `up` op). Existing `folder-*`, `up-file*`, `service-logs-*`, `sweep-*`,
     `status*`, `explain*`, `config-*`, `list*`, `head*` goldens prove no
     non-signal change.

### Step 2 (done in this slice): `git` and `overlay` client routes

3. **`workspace git`/`overlay` cancellation and op**
   - Go: `workspace_git.go:31-230`, `workspace_overlay.go:31-43,50-101,193-222`,
     `workspace_call.go:14-21`; tar walk `workspace_overlay.go:108-176` has no
     context, so only the control calls are cancellable; `op=workspace`
     (`workspace_command.go` does not re-run `setupLogging` for them).
   - C++ before this step: `workspace_git_create` and `client_overlay_up`
     omitted `cancelled`; `workspace_git_ls`/`rm` and `workspace_overlay_names`/
     `ls`/`rm` already called `workspace_call`, which has the predicate, but
     their failures were reported as `ERROR` lines (`report_failure`), not
     Go's `cancelled` line; `overlay_tar_walk` (`:1378-1450`) has no check,
     matching Go.
   - Fix (ported): `request.cancelled = &control_call_cancelled` set in
     `workspace_git_create` and `client_overlay_up`; `report_failure` now
     follows Go's `Main` rule (`main.go:128-134`): when
     `control_call_cancelled()` is active it writes the Go `cancelled` line
     with `op=workspace` and the wrapped message Go produces (e.g.
     `workspace: listing the gits: context canceled`), else the `ERROR` line;
     the `down` call failures of `git rm`/`overlay rm` also go through
     `report_failure`.
   - Go-recorded cases (recorded in this slice):
     `cancel-git-ls-sigterm`, `cancel-git-create-sigterm`,
     `cancel-overlay-ls-sigterm`, `cancel-overlay-create-sigterm` (gated
     control replies, 587-case golden); existing `git-*` and `overlay-*`
     goldens stayed equal.

### Step 3 (done in this slice): `agent` route

4. **`workspace agent`**
   - Go: `folder_agent.go:691-746` (`callRequestReply(ctx, ...)` at `:733`);
     `op=agent` (`workspace_command.go:82`).
   - C++ before this step: `cpp/core/agent_client.cpp:414` called
     `control::call` without a cancel predicate; `workspace_agent_command`
     reported errors with `report_workspace_error(..., "agent")`, never the
     `cancelled` line.
   - Fix (ported): `ws::agent::run` takes an optional `cancelled` predicate
     (default null for the standalone workspaced agent binary) and sets it on
     its `control::Call`; `workspace_agent_command` passes
     `&control_call_cancelled` and reports the Go `cancelled` line with
     `op=agent` when the reply was interrupted (else the `ERROR` line); exit 1.
   - Go-recorded cases (recorded in this slice): `agent-cancel-status-sigterm`
     and `agent-cancel-sync-sigterm` (SIGTERM during gated `agent status` /
     `agent sync` replies, 589-case golden); existing `agent-*` goldens stayed
     equal.

### Step 4 (done in this slice): local container commands `ps`/`down`/`rm`/`logs`

5. **`workspace ps|down|rm|logs` and systemctl cancellation parity**
   - Go: `workspace.go:371-473`, `workspace_rm.go:21-156`,
     `workspace_logs.go:51-110`, `workspace_unit.go:72-105` (`sessionCommand`
     at `:89`, `ctx.Err()` checked after the child exits at `:93-95`);
     `op=workspace` (`workspace_command.go:130-147` no re-`setupLogging`).
   - C++ before this step: `workspace_ps_command`, `workspace_down_command`,
     `workspace_logs_command`, `workspace_rm_command` reported the unit-show /
     stop errors as `ERROR` lines; `workspace_systemctl` killed the child on
     cancel instead of waiting for it.
   - Fix (ported): `workspace_systemctl` now waits for its child (and for a
     spawn failure, still checks the context first as Go does) and returns
     code -1 / `"context canceled"` only after it exits, matching Go's
     `sessionCommand` + `ctx.Err()` check; the `workspace_unit_show` /
     `workspace_stop_unit` failure paths of `ps`/`down`/`logs`/`rm` and `rm`'s
     release call go through `report_failure`, so a cancelled run reports the
     Go `cancelled` line with `op=workspace` and exit 1.
   - Go-recorded cases (recorded in this slice): `ps-cancel-sigterm`,
     `down-cancel-sigterm`, `rm-cancel-sigterm`, `logs-cancel-sigterm` with a
     gated stand-in `systemctl` (593-case golden); existing `ps-*`, `down-*`,
     `rm-*`, `logs-*` and the up-name/run-container cancel goldens stayed
     equal.

## Port steps

Plan step count: 4.

1. Write this plan (done in the first commit).
2. Port Step 1 (done): process-wide SIGINT/SIGTERM handler, control-call
   predicate, Go `cancelled` line for the control-client routes, unify the
   existing `up -name`/`run-container` handlers, record
   `cancel-folder-lease-sigterm` and `cancel-up-control-sigterm` from Go; run
   `cpp/run-tests.sh -R 'Client|Workspace|ControlClient|Flag|Tar|Module|GoFlag'`
   in `release` then `testhooks`; commit.
3. Port Step 2 (`git`/`overlay`, done) and Step 3 (`agent`, done) with their
   recorded cases; run the same gate; commits.
4. Port Step 4 (`ps`/`down`/`rm`/`logs` systemctl parity and `cancelled`
   line, done) with its recorded cases; run the same gate; commit.
   Remaining plan steps: none.
