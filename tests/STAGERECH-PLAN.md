# `folder -op rechain`: Go behaviour, C++ status and port steps

Oracle: Go in `internal/engine` at this worktree (HEAD `604fc4a7`), read from
the source and checked against Go-recorded outputs:
`~/scratch/overlayfs-pipeline/STAGEPASS-recheck5/probe2.out` (probe2 case
`rechain-no-base`), `tests/protocol/folder-rechain-refusals.golden`
(`rechain-missing`, `rechain-wrong-owner`) and
`tests/protocol/folderops-probe.golden` (`rechain-garbage`, `rechain-garbage-id`).
No expected value in this port is invented: every one of them names the Go
file and line that produces it.

The C++ command body today (`cpp/core/commands.cpp:5759-5773`) takes the folder
lock, loads the record, checks the owner and then always answers
`folder rechain not implemented`. The existing `cpp/core/folder_rechain.cpp`
body (`folder_rechain`, `finish_rechain`, `roll_back`, `recover_rechain`) was
written against a different model: it re-takes `folder-<id>` (`folder_rechain.cpp:1538`),
creates `views_root/<view>` directories instead of Go's `SnapshotStore::view`,
mounts the folder with the in-process `start_folder_mount` supervisor instead
of starting the systemd mount units, and never runs the `folder-job` unit or
the settle job. Its `*.rechain` journal encoding matches Go's
(`cpp/core/journal_folder.cpp:645-741`), but the recovery arm does not dial,
does not use units, and rolls back without Go's settle job.

## Go command body, step by step

`folderRechain` (`internal/engine/folder.go:1176-1298`). Exit code classes come
from `folderCommand`'s deferred logger (`folder.go:433-438`) and
`exitCode` (`main.go:185`): `usageError` = 2, lock timeout = 75, every other
error = 1. `cfg.folderJobWait` is `cfg.lockTimeout()` for a request
(`folder.go:429-431`). No lease check and no kind-specific action beyond
`folderKindOf`.

### Port step 1 — admission through `dial`

Go order:

1. `lockFolder(cfg, id)` (`folder.go:1177-1181`): `state/locks/folder-<id>`
   exclusive, waiting `lockTimeoutSeconds`; busy -> lock refusal 75.
2. `loadFolder(cfg, id)` (`folder.go:1182-1185`): missing record -> usageError
   `folder <id> does not exist` (2); unparsable record -> 1.
3. `folderKindOf(r)` (`folder.go:1186-1188`, `folder_kind.go:42-50`): `""`/`git`
   and `overlay` pass; any other kind -> ordinary error
   `folder <id>: its record names kind %q, and this release knows only "git" and "overlay"`
   with `clipClient(r.Kind)`, exit 1.
4. `folderAllowed(r, uid)` (`folder.go:1189-1191`, `folder.go:473-478`):
   caller must be the service uid or the record owner, else usageError
   `folder <id> belongs to uid <owner>, not to the caller (uid <caller>)`, 2.
5. `loadProject(cfg, r.Project)` (`folder.go:1192-1195`, `project.go:419-442`):
   invalid project name is usageError (2); missing record
   (`project <name> does not exist on this service`), malformed record and
   malformed stored file are ordinary errors (1).
6. `dial(cfg)` (`folder.go:1196-1200`, `main.go:596-617`): `os.Stat(cfg.Socket)`
   failure or non-socket -> `plugin socket <path> is missing or not a socket
   (is `serve` running?): <stat error or <nil>>`; a bounded readiness `Stat`
   (`readonlyPluginTimeout()`, 10 s when the key is 0) -> `plugin unresponsive:
   Stat timed out after <N> s` or `connect to plugin <path>: <err>`; then
   `openStoreShared(cfg.Root)` -> `open snapshot store <root>: <err>`. Any of
   these is an ordinary error (1).

C++ status: `commands.cpp:5759-5773` locks, loads and checks the owner
(`command_usage_error` matches the recorded missing/foreign refusals); it has
no kind check, no `load_project`, and no `dial`. `dial_snapshot_plugin`
(`cpp/core/snapclient.cpp:58-`) reproduces the Go socket/readiness texts, and
`commands.cpp:5605-5618` already pairs it with `SnapshotStore::open_shared`
and the `open snapshot store <root>: ...` wrapper.

Fix needed: after the owner check, add the kind check with Go's text
(`clip_client`, `go_quote`), `ws::load_project(project_config_of(*cfg), ...)`
with Go's name-usage classification (the shape already used by the `create`
branch at `commands.cpp:5662-5667`), then plugin dial with the 10 s default
plus `SnapshotStore::open_shared(cfg.root)`; failures go to `fail_with` (1).
The record's kind may be `overlay` (fixture `rechain-no-base` is one); the
check must accept both known kinds and only refuse unknown ones.

Go-recorded cases satisfied by this step: probe2 `rechain-no-base`
(`rechain-no-base` exits 1 with the plugin-socket message twice on stderr and
one audit record, and `state/locks/folder-leased` exists on disk);
`rechain-missing` and `rechain-wrong-owner` in
`tests/protocol/folder-rechain-refusals.golden`.

### Port step 2 — snapshot walk and the base

7. `walkRecords(ctx, sn)` (`folder.go:1201-1204`, `project.go:999-1003`):
   every snapshot of the store in a map name -> `Info`.
8. Default base when `-base` is empty (`folder.go:1205-1218`):
   `kindOf(p).Generation(ctx, p, records)` (`base_kind.go:41-49`):
   - git (`git_base.go:20-24`, `git_base.go:66-94`): `git -C p.repo rev-parse
     --verify --quiet refs/heads/published` fails -> `""`; else `git -C p.repo
     rev-list --first-parent --max-count=256 refs/heads/published --`, first
     oid whose `<name>.<epoch>.git-<oid>` or `flat-<...>` is a committed
     record.
   - overlay (`overlay_base.go:416-429`): current entry of
     `<projects>/<name>.overlay/versions.json`, key
     `<name>.<epoch>.dir-<N>`, when that key is a committed record; else `""`.
   - `""` -> ordinary error `folder: project <name> has no generation on its
     published line` (1).
   - `base = strings.TrimPrefix(gen, p.prefix(p.state.Epoch))`; `p.prefix` is
     `<name>.<epoch>.git-` (`project.go:417`), so an overlay generation key
     passes through unchanged.

C++ status: `generation_of` (`cpp/core/commands_ops.cpp:273-308`, git only,
`SnapKind` records) and `overlay_generation` (`cpp/core/overlay_base.cpp:1387-1402`,
takes `SnapshotRecords` = name -> kind text) exist; `pinned_records`
(`cpp/core/folder_lifecycle.cpp:1466-1476`) walks a `SnapshotStore` into
`SnapshotRecords` but is in an anonymous namespace; neither is called from the
rechain command.

Fix needed: share `pinned_records` (or walk in the command), dispatch on the
project record's `kind` (`ProjectRecord::kind`; `""`/`git` -> `generation_of`,
`overlay` -> `overlay_generation` with `OverlayProject{name, epoch}`), apply
`TrimPrefix` and the no-generation error text. Note the existing C++
`generation_of` error text uses `verify.error().to_string()` where Go's
`generationOf` only wraps `rev-list` failures; verify that path against a Go
recording before relying on it.

### Port step 3 — base checks and the equal-base early return

9. Published line (`folder.go:1221-1223`): `git -C p.repo merge-base
   --is-ancestor <base> refs/heads/published` non-zero -> usageError
   `folder rechain: <base> is not on the published line of <name>` (2).
10. Descendant (`folder.go:1224-1226`): `git -C p.repo merge-base
    --is-ancestor <r.Git.Base> <base>` non-zero and `r.Git.SentObjects == ""`
    -> usageError `folder rechain: <base> does not descend from the folder's
    base <r.Git.Base>` (2).
11. Snapshot (`folder.go:1227-1232`): `gen = <name>.<epoch>.git- + base`; neither
    `gen` nor `flat-gen` may be absent or non-committed -> usageError
    `folder rechain: <base> has no snapshot <gen>` (2).
12. Equal base (`folder.go:1233-1235`): `base == r.Git.Base` ->
    `printFolder(cfg, r, asJSON)` and exit 0 (`folder.go:1599-1645`): JSON is
    `folderView` (`folder.go:1554-1597`) plus newline; text is the tab-separated
    row with `folderUnitState` and the optional `lost`/`restored`/`conflict`/
    `waiting`/`lease`/`cleaned` lines.

C++ status: no check in the rechain command. `folder_view_json` and
`folder_print_text` exist in an anonymous namespace in `commands.cpp:3781-3877`
(used by `ls`/`status`), including `folder_unit_state`'s Go `hostCtl` query.

Fix needed: run both `merge-base --is-ancestor` checks through the git capture
helpers (`lifecycle_capture_git` or `rechain_git_capture`; `p.repo` is
`<projects>/<name>.git`), map non-zero to the two usageError texts, do the
record lookup on `pinned_records`, and reuse the existing folder view/text
printers for the equal-base return. Go dereferences `r.Git` unconditionally at
`folder.go:1224/1233` (no nil guard); an overlay record with `git: null`
reaching this point in Go would panic. That is a source reading, not a run;
no Go recording covers it, so the port must not invent a refusal for it — the
first slice that reaches this file should record what Go actually does.

### Port step 4 — journal write

13. Build `folderJournal{Base: base, OldBase: r.Git.Base, Generation: gen,
    View: fmt.Sprintf("folder-%s-%d", id, r.Views+1), OldView: r.View,
    Started: time.Now().UTC().Format(time.RFC3339)}` (`folder.go:1236-1239`,
    struct at `folder.go:1306-1314`), write it atomically to
    `state/folders/<id>.rechain` (`saveJournal`, `folder.go:1321-1327`), then
    `killPoint("folder-journaled")` (`folder.go:1243`). Nothing destructive has
    happened yet: the recovery of a kill here rolls back and removes the journal.

C++ status: `FolderRechainJournal` and `write_folder_rechain_journal`
(`cpp/core/journal_folder.hpp:155-164`, `.cpp:645-656`) already encode the same
fields in Go's order with `lowers,omitempty`; `WS_KILL_POINT` exists. The
journal is only written inside the wrong-shape `folder_rechain()`
(`cpp/core/folder_rechain.cpp:1548-1559`), never from the command.

Fix needed: command-side journal creation with Go's exact view name, old view
and RFC3339 UTC `started`, then the kill point at the command's position.

### Port step 5 — `chainLowers` and the view

14. `chainLowers(ctx, cfg, sn, gen, j.View)` (`folder.go:1244-1247`,
    `folder.go:562-582`):
    - `lockMaintenance(cfg, LOCK_SH)` (`ops.go:252-259`): maintenance gate
      shared with `lockTimeout`, released once `maintenance.lock` is held
      shared.
    - `snapshotDepth(ctx, sn, gen)` (`publication.go:325-349`): a `flat-<gen>`
      checkpoint must be committed with no parent (else `invalid checkpoint
      "<flat>"`); otherwise walk `gen`'s parents by `Stat`, each committed
      (else `parent "<key>" is not committed`), errors wrapped `inspect
      checkpoint`/`inspect parent`.
    - `sn.View(ctx, key=j.View, source)` -> `folder: view of <source>: <err>`.
    - `mountLowers` (`folder.go:585-599`): exactly one mount; `bind` -> its
      source, else the `lowerdir=` option split on `:` (top first); failure
      removes the key (`sn.Remove`) and returns `folder: a view has ...` or
      `folder: a view mount of type ... names no lowerdir`.
    - On `chainLowers` error `folder.go:1245-1246` removes the rechain journal
      and returns the error.
15. Save the journal again with `Lowers` (`folder.go:1248-1250`), then
    `killPoint("folder-view")` (`folder.go:1251`).

C++ status: `chain_lowers` (`cpp/core/folder_lifecycle.cpp:371-397`) takes
maintenance locks **exclusive** and never releases the gate after taking the
lock, skips `snapshotDepth`, calls `world.snaps->view(view, generation)`,
calls `mount_lowers`, and removes the view on failure. It is in the item-local
anonymous namespace and its `LifecycleWorld::lock_timeout` is not wired from
the rechain command. The current `folder_rechain()` instead creates a
directory `views_root/<view>` (`folder_rechain.cpp:1560-1563`), which Go never
does.

Fix needed: expose a Go-faithful `chain_lowers` (shared maintenance locks, gate
closed after the lock is taken, `snapshotDepth` validation, `SnapshotStore::view`
with the journal's view key, removal on `mountLowers` failure), use it from the
command, and remove the `views_root` directory model from the rechain path.
Also carry Go's "remove the journal when `chainLowers` fails" arm.

### Port step 6 — stop mount units and run the rechain job

16. `stopFolderMount(cfg, r)` (`folder.go:1252-1254`, `1106-1114`):
    `hostCtl(cfg.folderCtlUnit(id), "/usr/bin/systemctl", "--user", "stop",
    <service>-folder@<id>.service)` then the same for
    `<service>-folder-git@<id>.service`. `hostCtl` (`folder.go:296-300`, unit
    name `folder.go:302-304`) is `systemd-run --user --wait --pipe --quiet
    --collect --unit=<service>-folder-ctl@<id>-<6hex>.service -E
    XDG_RUNTIME_DIR=/run/user/<uid> -E DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/<uid>/bus`
    plus argv, under `userManager`'s scrubbed environment and `Dir=/`. A
    non-zero status is an error unless the combined output contains
    `not loaded`: `folder <id>: stop unit <unit>: exit status N: <out>`. On
    failure it calls `rollBackRechain(ctx,cfg,sn,r,j,err)` and returns that
    result. `killPoint("folder-stopped")` (`folder.go:1255`).
17. `runRechainJob(ctx, cfg, r, j)` (`folder.go:1256`,
    `folder.go:1341-1345`) = `folderJob(ctx,cfg,r,&folderPending{Op:"rechain",
    Base:j.Base, OldBase:j.OldBase, NewLowers:j.Lowers}, &report)`
    (`folder.go:989-1067`):
    - context already cancelled -> refusal `folder <id>: the rechain job not
      started: cancelled: <cause>; the operation stays pending for the next
      round`;
    - probe `lockFolderJobWithin(cfg, id, cfg.folderJobWait)` (a request waits
      `lockTimeout`; busy -> `folder <id>: rechain job deferred (pending, the
      next round retries): a previous job of the folder still runs: ...`);
    - set `r.Pending = pending`, `saveFolder`;
    - `systemd-run --user --wait --pipe --quiet --collect --unit=<service>-folder-job@<id>.<6hex>.service
      -p "Description=overlayfs-pipeline folder <id> rechain"`, test builds
      only `-E BUILD_SNAPSHOTTER_TEST_KILL_AT/KILL_ONCE`, then `<self>
      folder-job -config <cfg.path> -id <id>` (`self` is `engineBin()`);
    - wait; on context cancellation stop the unit through `hostCtl(systemctl
      --user stop <unit>)` and return the refusal text with `stopped`/`not
      stopped: ...`; a job exit 143/130 is `cancelled by a signal (exit N):
      <stderr>`; any other non-zero is `folder <id>: the rechain job (unit
      <unit>) failed: <exit status>: <stderr>`; stdout must unmarshal into the
      report JSON (`the rechain job printed no report: ...` otherwise).
    - The job body (`folder.go:1725-1735`, `commands.cpp:6318-6342` in C++)
      loads the project, sanitizes the folder repo, and runs
      `runRechainScript(..., "rechain", <project repo>/objects, r.Lowers,
      r.Pending.NewLowers, r.Pending.Base)`; the C++ job already does this via
      `run_rechain` (`folder_rechain.cpp:1453-1533`).
18. Job error with `r.planDir()/plan.json` present (`folder.go:1277-1284`):
    return `%w; the rechain's plan exists, so the next recovery pass finishes
    it` **without** rolling back (the upper may be half written); otherwise
    `rollBackRechain(..., err)`.

C++ status: `stop_folder_mount_units` (`folder_lifecycle.cpp:679-698`) and
`run_folder_job` (`folder_lifecycle.cpp:969-1081`) implement the same Go units,
flags, env scrubbing, cancellation and error texts, but both are in
`folder_lifecycle.cpp`'s anonymous namespace, `run_folder_job` returns
`expected<void>` and discards the job's stdout (no report), and it takes a
`LifecycleWorld` whose fields the rechain command would have to populate.
`folder_rechain()` instead calls `stop_live` (stops a `SupervisedMount` daemon
directly, `folder_rechain.cpp:1088-1095`) and runs `run_rechain` in-process
(`folder_rechain.cpp:1575`), so no `folder-job` unit, no pending record, no
job lock, and its plan-exists failure lacks Go's suffix
(`folder_rechain.cpp:1577-1579`).

Fix needed: expose the two unit helpers (or factor a shared header) so the
rechain command stops the mount units and runs the job unit with the pending
`rechain` record, returning the job's stdout/report; add Go's plan-exists
suffix and the deferred/cancelled texts. The command already builds a
`LifecycleWorld` for `release` (`commands.cpp:5862-5891`) whose
`config_path`/`self_path`/`cancel` the job runner needs; `folder_job_wait`
must be `lock_timeout_seconds` for a request.

### Port step 7 — waiting/rollback, finish, output, logs

19. Waiting (ruling F8, `folder.go:1257-1276`): when `runRechainJob` returns
    no error and `report["waiting"]` is a non-empty string:
    - `rollBackRechain(ctx,cfg,sn,r,j,nil)` (`folder.go:1380-1398`): run the
      `settle` job through `folderJob` (`Op:"settle"`, `folder.go:1742-1752`:
      unmount `scratch/view` and `scratch/mnt` quietly, remove `scratch`,
      `rechain-plan.tmp`, `rechain-plan`), `sn.Remove(j.View)` ignoring
      not-found (other errors fail), clear `r.Pending`, `saveFolder`,
      `startFolderMount`, remove the journal, return the cause (`nil` here);
    - set `r.Git.WaitingRechain = &folderWaiting{At: now RFC3339, Reason:
      why, Base: base}`, `saveFolder`;
    - `logger.Warn("folder rechain deferred to the folder's next request",
      folder, base, reason)` (`folder.go:1269`);
    - `asJSON`: `folderView` plus `"rechain": report`, JSON line; else
      `printFolder(cfg, r, false)` (`folder.go:1270-1275`); exit 0.
20. Successful job (`folder.go:1285-1297`): clear `r.Git.WaitingRechain`,
    `finishRechain(ctx,cfg,sn,r,j,report)` (`folder.go:1350-1376`):
    - if `r.View != j.View`: `r.Views++`; `r.View, r.Lowers, r.Git.Base,
      r.Generation, r.Git.GenCommit = j.View, j.Lowers, j.Base, j.Generation,
      j.Base`; `r.Git.Head = report["head"]`; `r.Git.Conflicts =
      jsonStrings(report["conflicts"])`; `r.Git.Cleaned = {Base: j.Base,
      Files: len(deleted_build_outputs), Bytes: uint64(deleted_build_bytes)}`;
      `r.Git.Rechains++`; `r.Pending = nil`; `saveFolder`;
    - `killPoint("folder-recorded")`;
    - `sn.Remove(j.OldView)`; any error except not-found is
      `logger.Warn("folder: old view not removed", folder, view, error)`;
    - `killPoint("folder-old-view-removed")`;
    - `startFolderMount(cfg, r)` (`folder.go:1071-1104`): repository unit
      `<service>-folder-git@<id>.service` first when `r.Git != nil &&
      r.Git.Repo != ""`, then tree unit `<service>-folder@<id>.service`; each
      skipped when `folderUnitStateOf` reports `active`; started with
      `hostCtl(cfg.folderCtlUnit(id), "/usr/bin/systemd-run", "--user", "--quiet",
      "--collect", "--unit=<unit>", "-p", "Description=overlayfs-pipeline folder
      <id> (<project>) <tree|repository>", "-p", "Type=forking", "-p",
      "Restart=on-failure", "-p", "RestartSec=1", "-p",
      "ExecStopPost=-/usr/bin/fusermount3 -u -z <mountpoint>", self,
      "folder-mount", "-config", cfg.path, "-id", id [, "-git"])`, failure
      `folder <id>: start unit <unit>: <err>: <out>`;
    - `os.RemoveAll(r.planDir())`, then remove the journal.
21. Success log and output (`folder.go:1289-1297`):
    `logger.Info("folder rechained", folder, base, head, conflicts,
    written, deleted_build_outputs, dropped_same_as_new_lower)` where the
    value attrs are string lengths and `head` the report's head; `asJSON`:
    `folderView` plus `"rechain": report`, JSON line; else
    `printFolder(cfg, r, false)`; exit 0.

C++ status: `finish_rechain` (`folder_rechain.cpp:1122-1174`) updates the
record and fires the two kill points, but removes the old view as a directory
under `views_root` (`remove_view`, `1111-1120`) instead of `sn.Remove` with a
WARN, starts the mount by spawning `start_folder_mount` directly
(`start_live`, `1097-1109`) instead of the systemd units, and has no logger
records or command output. `roll_back` (`1176-1191`) removes the view
directory, clears pending, saves, starts the direct mount and removes the
journal; it never runs the settle job and cannot return the cause identity.
`folder_rechain()` (`1535-1613`) rolls back on waiting but returns the job
JSON only, without setting `WaitingRechain` or logging the WARN.

Fix needed: port these four arms with Go's helpers: settle job through the
job runner, `sn.Remove` with WARN, unit-based `startFolderMount` (repository
first), plan/journal removal, the five `logger.Info` attrs, the WARN text, and
the JSON/text output with `"rechain"` appended to `folderView`. Keep
`sn.Remove` errors other than NotFound a WARN, not an error. Exit codes stay
0 on wait-deferred and success, 1 on ordinary failures, 2 on usage refusals,
75 on lock/cancellation waits.

### Port step 8 — recovery of `*.rechain` (`recoverOne`)

Go `folderRecover` (`folder.go:1452-1467`) lists `state/folders/*.rechain`
when `-id` is empty (or uses the named id even without a journal), then
`recoverOne(ctx,cfg,id)` (`folder.go:1470-1514`):

1. `lockFolderWithin(cfg, id, 0)`; busy -> `logger.Info("folder recovery
   deferred: the folder is busy", folder, error)` and return nil.
2. `loadJournal`; missing -> nil; parse error -> `folder <id>: parse its
   rechain journal: <err>` (so `folderRecover`'s `folder <id>: %w` wrap yields
   the double prefix recorded in `folderops-probe.golden` `rechain-garbage`).
3. `loadFolder`.
4. `dial(cfg)` — recovery dials the plugin/store itself.
5. Switch:
   - `r.View == j.View`: `logger.Info("folder rechain recovered: rolled
     forward from the record", folder, base)`; `finishRechain(..., nil)`.
   - `len(j.Lowers) > 0 && fileExists(r.planDir()/plan.json)`:
     `stopFolderMount`; `runRechainJob`; error returns; `logger.Info("folder
     rechain recovered: rolled forward from its plan", folder, base)`;
     `finishRechain(..., report)`.
   - else: `cause = fmt.Errorf("folder %s: rechain onto %s interrupted before
     its plan", id, j.Base)`; `err := rollBackRechain(..., cause)`; if
     `err != cause` return `err` (rollback failure); `logger.Info("folder
     rechain recovered: rolled back", folder, base)`; return nil.

C++ status: `recover_folder_journals` (`folder_lifecycle.cpp:1354-1392`)
already takes the lock, logs the busy deferral and reads the journal in Go's
order, producing the recorded double-prefix parse error. `recover_rechain`
(`folder_rechain.cpp:1615-1679`) does not dial, checks `record.view ==
journal.view` and logs the Info before `finish_rechain` (Go logs before
calling finish too), rolls forward with `stop_live` + in-process `run_rechain`
instead of `stopFolderMount` + the job unit, and rolls back with `roll_back`
(directory view removal, no settle job, no `startFolderMount` units). Its
rollback returns success/failure without Go's cause-identity check, and the
command's `world.recover_rechain` lambda (`commands.cpp:5823-5847`) builds a
`RechainWorld` from the old model (`views_root`, `object_store`, mount
request) rather than the dialed store and unit world.

Fix needed: dial in `recover_rechain` (plugin + store, as `RecoveryStore::open`
does for create/remove), execute Go's three arms with units/job/`sn.Remove`,
carry Go's `cause` return semantics and Info text/attrs. The rechain journal
encoding already matches the format corpus; no change there.

## Go-recorded test cases

| Case | Recorded from Go | What it proves | Port step |
| --- | --- | --- | --- |
| probe2 `rechain-no-base` (`~/scratch/overlayfs-pipeline/STAGEPASS-recheck5/probe2.out`) | Go `workspaced` on the overlay project/folder fixture with no plugin socket | lock, load, kind, owner, project load, then `dial`'s socket refusal: exit 1, two stderr ERROR records, one audit record, `state/locks/folder-leased` on disk | 1 |
| `rechain-missing`, `rechain-wrong-owner` (`tests/protocol/folder-rechain-refusals.golden`) | recorded Go refusal golden, checked by `FolderOpsGo.RefusalsMatchRecordedGo` | lock/load missing usageError (2); foreign owner usageError (2) | 1 (held) |
| `rechain-garbage`, `rechain-garbage-id` (`tests/protocol/folderops-probe.golden`) | recorded Go probe golden, checked by `FolderOps.ProbeGolden` | recover's lock/journal read order and the double `folder <id>:` parse prefix | 8 (journal parse held today) |
| finish/recover rechain tests (`cpp/tests/folder_rechain_test.cpp` kill points) | Go's `folderRechain`/`finishRechain`/`rollBackRechain`/`recoverOne` order | journal-before-view, rollback before plan, roll-forward from plan, finish's record write, old-view removal and start | 4, 7, 8 |
| equal-base and base-check cases | none recorded yet; must be recorded from Go before steps 2-3 are accepted | published-line/descendant/snapshot usageErrors, equal-base printFolder | 2, 3 |

No target for these steps is taken from a C++ fixture's current behaviour;
`folder-rechain-refusals.golden` and the probe goldens above are the only
recorded expectations in the tree, and new goldens for steps 2-3 must be
recorded by running Go's `workspaced` first.
