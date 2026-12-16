# Folder create port plan

## Scope and oracle

`internal/engine/folder.go:folderCreate` (`folder.go:634-827`) is the service
side of `folder -op create`. There is no `folder_lifecycle.go` or
`folderLifecycle` in `internal/engine`; the C++ counterpart is
`cpp/core/folder_lifecycle.cpp`, which already carries the record/journal,
`undo_create` (`folder.go:903`), `recover_create` (`folder.go:923`), overlay
pinning and git preparation pieces, but the request child
`cpp/core/commands.cpp:5712-5744` still stops at `folder create not implemented`.
The client side (`folder.go:310-402`) is already ported in
`cpp/client_main.cpp:2288-2405`, including `--base` pack streaming on fd 3.

Create takes no lease: the lease belongs to `folder_lease.go` and to
`folder lease`. Create writes only the create journal (`<id>.create`), the
folder record and the folder store, runs the prepare job and starts the mount
units, and deletes the journal last. Its undo path is `undoCreate`
(`folder.go:903-920`); its recovery is `recoverCreate` (`folder.go:923-944`)
through the recovery pass.

Expected values come only from Go. Every refusal case below is recorded into
`tests/protocol/folderops-probe.golden` by
`tests/record_folderops_probe_go.py` running the Go binary, and every success
case is compared against a Go-run fixture (acceptance, `RunGoParity`-style
fixture or the Go test that measures the same function). The C++ case must
fail before the slice and pass after it.

Exit codes (Go `exitCode`, `main.go:185-201`): `usageError` 2, `refusal` 75,
other errors 1, success 0.

## Go call graph and C++ inventory

| Go piece | Line | C++ status | Gap |
| --- | --- | --- | --- |
| `folderClient` create parse, id choice, `--base` pack | `folder.go:310-402`, `project.go:1116-1168` | `cpp/client_main.cpp:2288-2405` | present; verify against wscli/acceptance golden |
| `folderCommand` flags, admission, `caller()` uid | `folder.go:404-470`, `daemon.go:1092-1105` | `cpp/core/commands.cpp:5697-5712`, `folder_caller` `commands.cpp:3544` | uid not passed to create yet |
| `loadProject`, name rule, path | `project.go:419-444`, `folder.go:638-644` | `cpp/core/project.cpp` `load_project`; `commands.cpp:5716-5724` | present |
| `folderID`, `newID()[:8]` | `folder.go:50`, `ops.go:69-75`, `folder.go:645-650` | `folder_id_ok`, `random_hex(4)` `folder_lifecycle.cpp:554` | id generation missing in command |
| `checkLinger` | `folder.go:954-963` | `folder_lifecycle.cpp:1598` internal only | not exported/called by create; stat error detail missing |
| `lockFolder` (`lockFolderWithin`) | `folder.go:480-482,535-540` | `lock_folder` `folder_lifecycle.cpp:558-561` | command does not take it |
| record exists refusal | `folder.go:659-661` | `commands.cpp:5735-5738` | C++ adds a non-ENOENT failure Go does not have |
| `folderCaps`, `parseSize`, reservation factor | `folder.go:620-632`, `config.go:293-298`, `project.go:386-400`, `spaceloop.go:49` | `parse_size` `project.cpp:199`; `default_worktree_reservation_bytes` only in `commands_ops.cpp` | caps not computed in create; `EngineConfig` lacks default reservation/folders/fuse fields |
| `folderKindForBase` | `folder_kind.go:56-64` | none in command path (spec carries `kind`) | resolve from `p.state.Kind`; refusal text uses empty record id |
| `folderWorkRules`, `folderBuildPaths` | `folder_shadow.go:105-117`, `project.go:125-131` | none | reject `,`/`:` paths; fill build_dirs/ignored_work |
| record fields (`Store`, `Parent`, `Mount`, git paths, `Views`, `View`, `Created`) | `folder.go:662-691`, `folder.go:187-216`, `folder_repo.go:48-55` | `FolderRecord` `journal_folder.hpp:125-153`; `folder_create` `folder_lifecycle.cpp:1805-1826` | record assembly handed in through `FolderCreateSpec` `folder_lifecycle.hpp:92-111`; no folders-dir/service-name resolution |
| create journal, store dir, kill point | `folder.go:692-710`, `folder.go:888-901` | `write_folder_create_journal` `journal_folder.cpp:625`; `folder_create` `folder_lifecycle.cpp:1829-1841` | present in core, not reached from command |
| `dial(cfg)` snapshot store | `main.go:596-617`, `folder.go:711-716` | `RecoveryStore::open` `folder_lifecycle.cpp:1350`; `world.snaps` caller-supplied | create has no dial/cleanup path |
| `kindOf` and overlay base pin | `base_kind.go:41-49`, `folder.go:726-764,831-886`, `folder.go:562-600` | `pin_overlay_folder` `folder_lifecycle.cpp:1722-1762`, `overlay_create_base` `1674-1719`, `chain_lowers` `381-408` | core present; command not wired; no snapshot store |
| git base: published ref, `--base`, sent objects | `folder.go:765-785`, `project.go:904-965,1171-1188`, `folder.go:600-618` | `published_commit` `folder_lifecycle.cpp:1755`; `receive_objects` `git_source.cpp:308` | `initBorrowing` and `nearestGeneration` missing; `folder_create` requires caller gen_commit |
| `folderJob` prepare unit, `startFolderMount` units | `folder.go:989-1104` | `folder_prepare_job` `folder_lifecycle.cpp:1246`; direct `prepare_dirs`/`build_folder_repo`/`run_rechain` `1893-1908`; `start_folder_mount` `folder_fuse.cpp:493` | C++ prepare/mount run in-process/direct fork instead of `systemd-run --wait` job and `--user` mount units |
| output `printFolder`, `folder created` log | `folder.go:762-763,825-826,1599-1645` | `folder_view_json` `commands.cpp:3836`, `folder_print_text` `commands.cpp:3883` | create returns printed only for JSON; no text line; no log record |
| `undoCreate`/`recoverCreate` and kill points | `folder.go:903-944` | `undo_create` `folder_lifecycle.cpp:1323`, `recover_create` `1449`, kill points `1832/1883/1891/1913/1921`, `folder_repo.cpp:1416` | present; create error cleanup must call it with the dialed store |
| daemon ledger admission | `daemon.go:1252-1262,1326-1331,1381-1395`, `spaceloop.go:230-278,319-378,436-525` | `SpaceLedgerState::fits` `space_ledger.cpp:131`; `SpaceLoopRunner` `space_loop.cpp:90` | no `admit`, `folderCreated`, `dropFolder`, queue or kick; `space_loop.hpp:16-20` records this |
| post-reply folder pass and agent channel sync | `daemon.go:1381-1395`, `folder_agent.go:80-118` | `control_server.cpp:1464-1472` reaper only | folder pass kick and agent-channel sync only on `swarm/AGENTSRV` (commit `1c60b8a5`), not in `main` |

## Ordered steps

### Step 1. Command admission through refusals and the folder lock

Files: `internal/engine/folder.go:634-661,954-963`;
`cpp/core/commands.cpp:5712-5744`; `cpp/core/folder_lifecycle.cpp:558,1598`;
`cpp/core/folder_lifecycle.hpp`.

C++ status: project load, path refusal, bad-id refusal and exists refusal are
present; id generation, `checkLinger`, folder lock and exact order are missing
(`commands.cpp:5726-5742`). The stat branch `errno != ENOENT` is a C++ addition
that Go's `if _, err := os.Stat(...); err == nil` does not make.

Fix: in the create branch: `load_project`; path refusal; generate
`project-<4 random bytes hex>` when `-id` is empty; validate `folder_id_ok`;
call exported `ws::check_linger()` (align its stat refusal text to Go's
`... does not linger (stat PATH: ...): ...`); take `lock_folder` with
`lock_timeout_seconds` and map `ETIMEDOUT` to exit 75 through
`folder_lock_failure`; check `folder_record_file` existence and return usage
error `folder <id> exists`. Keep the lock until the step's boundary; the
`folder create not implemented` sentinel remains after admission only for the
next slice.

Go-recorded case: new probe golden cases `create-lock-busy` (hold
`folder-leased`, exit 75 with Go lock text), `create-exists` (exit 2), and
`create-pathless` (project file without `path`, exit 2), plus
`create-bad-id` and `create-missing-project`; existing `create-no-project`
stays. `create-lock-busy` also proves the lock is taken before the exists
check.

### Step 2. Record assembly (owner, caps, kind, work rules, fields)

Files: `internal/engine/folder.go:620-691,187-216,954-963`;
`internal/engine/folder_kind.go:56-64`;
`internal/engine/folder_shadow.go:105-117`;
`cpp/core/project.cpp:199`; `cpp/core/folder_lifecycle.cpp:1805-1826`;
`cpp/core/commands.hpp:44-119`, `cpp/core/control_config.hpp:34-35`.

C++ status: `FolderCreateSpec` requires the caller to have done all of this;
`EngineConfig` has no `folders`, `fuse_overlayfs` or
`default_worktree_reservation_bytes` (only `ControlConfig` does). `parse_size`
exists. No kind-from-base or work-rule refusal exists.

Fix: resolve owner gid with `getpwuid` (fallback uid); compute caps
`2 * defaultWorktreeReservation()` (default 256 MiB) with project overrides;
map project state kind through `folderKindForBase` (empty/git -> git, overlay ->
overlay, unknown refused with Go's `folder <id>...` text from
`folderKindOf`); reject build_dirs/ignored_work containing `,` or `:`;
assemble `Parent = foldersDir/id`, `Mount = Parent/basename(path)`,
`Store = root/folders/id`, `View = folder-<id>-1`, `Views = 1`, git
repo/empty_hooks/canonical/repo_parent/repo_mount, `Created` UTC RFC3339.
Resolve `foldersDir`: config `folders`, else
`<dirname(control)>/folders` in config form or `/run/<serviceName>-folders`
(Go `folder.go:187-198`).

Go-recorded case: `create-bad-kind` (project state kind unknown, exit 2 with
`folderKindForBase` text) and `create-bad-work-rule` (project `folder`
`ignored_work` containing `,`, exit 2 with `folderWorkRules` text); both reach
the refusal after the lock and before the journal, so the probe disk snapshot
stays deterministic.

### Step 3. Create journal, store directory, snapshot dial and error unwind

Files: `internal/engine/folder.go:692-725`;
`internal/engine/main.go:596-617`;
`cpp/core/folder_lifecycle.cpp:1323-1343,1350-1375,1829-1852`.

C++ status: journal write, store mkdir, kill point and `undo_create` exist in
`folder_create`; `Dial` is not implemented for create (`world.snaps` must be
supplied), and there is no dial-failure store/journal cleanup matching
`folder.go:711-716`.

Fix: dial through the same plugin/store path as `RecoveryStore::open` (probe
Stat then shared store); on dial failure remove the store and the create
journal and return Go's dial error; on every later error call `undo_create` and
wrap with `; undoing the create: ...` when undo fails. Preserve kill point
`folder-create-journaled`.

Go-recorded case: `create-no-socket` (valid project/id, config `socket` path
missing: journal and store are created, dial fails, both removed, exit 1 with
Go's `plugin socket ... is missing or not a socket` text) and
`create-store-exists` (`root/folders/<id>` pre-created: Mkdir fails, journal
removed, Go's `folder <id>: create its store ...: file exists` text).

### Step 4. Overlay base create path

Files: `internal/engine/folder.go:726-764,831-886,562-600`;
`cpp/core/folder_lifecycle.cpp:1674-1719,1722-1762,1854-1865`;
`cpp/core/folder_lifecycle.hpp:269-270`.

C++ status: pin under the project up lock, current-version refusal, chain
lowers, journal/record save and pending prepare are ported in core and unit
tested (`folder_lifecycle_test.cpp:430-560`); the command does not reach them,
and the log record is absent.

Fix: wire `kindOf(p)` -> overlay branch; refuse `--base` with Go's text; call
`pin_overlay_folder` under the snapshot store; run prepare, save pending nil,
start mount, remove journal; emit `folder created` Info with fields in Go order
(`folder`, `project`, `owner_uid`, `base`, `generation`, `lowers`, `kind`) and
print text/JSON like `printFolder`.

Go-recorded case: Go `overlay_create_test.go` fixture for version pin/refusal
texts, and `tests/folder_acceptance.py --only overlay` for a successful create
on an overlay base (host FUSE/systemd). The race refusal text
`overlay base ... changed during create; retry` is measured by a Go fixture
that changes the project record under the up lock.

### Step 5. Git base create path and `--base` object receive

Files: `internal/engine/folder.go:765-802`, `project.go:904-965,1171-1188`;
`cpp/core/folder_lifecycle.cpp:1755-1768,1867-1891`;
`cpp/core/git_source.cpp:308`.

C++ status: published ref resolution exists; `folder_create` expects precomputed
`base`/`generation`/`gen_commit`; `receive_objects` exists but there is no
`initBorrowing`, no `SentObjects` creation, no `cat-file -e` base refusal and
no `nearestGeneration` in the create path.

Fix: when `--base` is empty read `refs/heads/published^{commit}` of the project
repository (refusal `folder: project <p> has no published line: ...`); when
`--objects-fd` is set create `<store>/sent.git` borrowing canonical objects,
index the stream with `receive_objects`, and resolve against it; verify
`base^{commit}` (usage refusal `folder: base <oid> is not a commit the service
has (send it with --base from your repository)`); walk records and find the
nearest first-parent generation (`nearestGeneration`); `chainLowers`; set
`head=gen_commit`, `pending={op:"prepare",base:base}`, save record. Prepare
then materialize when `gen_commit != base`, recording `head=base` and
`materialized` from written+deleted.

Go-recorded case: successful create on a git project fixture
(`tests/folder_acceptance.py:326-356`, `s1_create_json`) and successful create
from a source module pack (`tests/folder_acceptance.py:668`,
`s2_offline_create`); `workspace_up_test.go:397-441` create chord for the
client-supplied flags. Existing offline/source pack fixture in
`cpp/tests/git_source_test.cpp` supplies the pack streams.

### Step 6. Prepare job, mount start units, kill points, output and logs

Files: `internal/engine/folder.go:989-1104`, `folder.go:1599-1645`;
`cpp/core/folder_lifecycle.cpp:1893-1934`;
`cpp/core/folder_fuse.cpp:493`; `cpp/core/commands.cpp:3836-3956`.

C++ status: `folder_create` calls prepare helpers and forks the FUSE daemon
directly; Go starts a transient `systemd-run --wait` `folder-job` unit and then
`systemd-run --user` `folder@<id>` / `folder-git@<id>` units through
`hostCtl`. C++ has `folder-job` and `folder-mount` unit commands
(`run_folder_unit`, `commands.cpp:6376`) and text/JSON folder printers, but
create does not call them.

Fix: run the prepare step through the folder-job unit path as Go does (probe
job lock, wait bound, cancellation on signal, report JSON), start the tree unit
always and the repository unit for git folders, skip an active unit, preserve
kill points `folder-create-journaled/view/repo/prepared/mounted`, remove the
create journal last, log `folder created` (git variant without `kind`), and
print `printFolder` text or JSON (`-json`) before returning 0.

Go-recorded case: the successful creates of Step 4/5 on the host compare the
printed text/JSON and the log lines; the existing folder kill-point matrix
(`folder_lifecycle_test.cpp`) and Go `journal_points` records compare the kill
point names; `tests/folder_acceptance.py` compares the mount units and output.

### Step 7. Undo and recovery proof for the wired create

Files: `internal/engine/folder.go:903-944`;
`cpp/core/folder_lifecycle.cpp:1323-1343,1449-1476,1524-1539`;
`tests/record_folderops_probe_go.py`.

C++ status: `undo_create` and `recover_create` are ported and the probe golden
already records create-journal recovery (`recover-sock`, `recover-sock-busy`,
`recover-sock-bad`, `remove-valid`, `remove-valid-fuse`). The create command never produces those
journals yet, so the end-to-end path is unproven.

Fix: make every failing create step after the journal call the same undo; keep
the journal on a killed process and let `folder -op recover` undo it; keep
`folder create recovered: undone` log.

Go-recorded case: extend the probe with a create failure after the journal
(e.g. `create-no-socket`, already in Step 3) and rerun the existing recover
case on the journal that create left (recorded from Go); kill-point recovery
is compared by `folder_lifecycle_test.cpp` and `DaemonRecovery`.

### Step 8. Daemon-side admission, budget/quota and post-reply hooks

Files: `internal/engine/daemon.go:1252-1262,1326-1331,1381-1395`;
`internal/engine/spaceloop.go:230-278,319-378,436-525`;
`cpp/core/control_server.cpp:1464-1472`;
`cpp/core/space_loop.cpp:45-190`; `cpp/core/space_ledger.cpp:131-230`.

C++ status: runtime gate for `folder -op create` already runs
(`control_server.cpp:1271-1300`, `commands.cpp:7991`); the space ledger has
`fits`/`reservation`/view but no admission queue, `admit`, `folderCreated`,
`dropFolder`, kick or sampler linkage. The post-reply reaper trigger exists
(`control_server.cpp:1472`); the folder pass kick and agent-channel create/release
sync are on `swarm/AGENTSRV` (`1c60b8a5`) but not `main`, so no create chord
runs here yet.

Fix: on a checked `folder -op create` request admit `kind=folder` with project
id and folder id against the ledger before spawning (`fits` handles free bytes,
user quota view, FUSE mount limit and memory/PSI; refusal names measured
numbers and consumers with exit 75); call `folderCreated(job, code==0)` when
the request ends and `dropFolder(id)` after a successful release reply; kick the
folder pass after successful non-`ls` folder requests and trigger the agent
channel sync for successful create/release when AGENTSRV lands.

Go-recorded case: `spaceloop_test.go` measured refusals (FUSE mount limit,
bytes with user quota, memory short, `folderCreated` release) and the Go daemon
answers; once AGENTSRV is merged, its create chord test is the end-to-end
proof; `RunGoParity`-style test compares the daemon reply and the space view.

#### Remaining admission gap in the daemon wiring

`SpaceLoopRunner`'s constructor (`cpp/core/space_loop.cpp:94-131`) wires only
`measure`, `dev_of`, `folder_cap`, `ceiling`, `publish` and `state_path`.
Three hooks and the wait are still missing or stubbed, so the daemon admits
against a narrower ledger than Go's `startSpaceLoop` (`spaceloop.go:1039-1079`):

- `warm` returns 0 (`space_loop.cpp:104`) instead of Go's `warmSize`
  (`spaceloop.go:1083`, the base kind's WarmSize from the base's snapshot
  through the control client). A create without a folder cap reserves
  `max(default, 0)` with `basis=default`, never Go's `warm tree` reservation.
- `steps` is never set (empty `SpaceAdmissionHooks::steps`); Go's `spaceSteps`
  (`spaceloop.go:1006-1026`) holds the `garbage` sweep step. With no steps
  `SpaceAdmissionLedger::episode()` (`space_ledger.cpp:536-562`) measures,
  runs nothing, measures again, finds the sample still not healthy and sets
  `exhausted_seq_ = episode_starts_`. The next `admit` iteration sees
  `exhausted_seq_ > queued_after` and refuses at once with exit 75, where Go
  queues the job and waits on `l.cond` (250 ms wake, deadline
  `recoveryDeadline = 2*reclaimPeriod`; `spaceloop.go:436-490`) for the loop,
  reclaim or a release to make room.
- `consumers` is never set (empty); Go sets `l.consumers = largestConsumers`
  (`spaceloop.go:959,1058`), so the refusal text lacks Go's
  `; largest consumers: ...` sentence.
- Go's `rateOK`/throttle (`spaceloop.go:420-434`) and the cond broadcast made
  by `folderCreated`/`dropFolder`/`observe` are not in the C++ admit: it runs
  under `SpaceLoopRunner::ledger_mu_`, re-measures in a tight `guard < 1000`
  loop, and returns `admission ledger did not settle` for a job queued behind
  another one instead of waiting.

Remaining work: port `warmSize`/`baseKind.WarmSize` into `hooks.warm`,
`largestConsumers` into `hooks.consumers`, the reclaim `garbage` sweep into
`hooks.steps`, and Go's queued wait (`rateOK`/throttle, cond wait with the
recovery deadline and the loop's wake) in place of the inline episode loop.
