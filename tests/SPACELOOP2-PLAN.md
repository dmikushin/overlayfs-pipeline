# SPACELOOP2 plan: space-ledger admission, reclaim, kick and release

Baseline: `main` at `724d262a`. Go reference: `internal/engine/spaceloop.go`,
`internal/engine/daemon.go`, `internal/engine/config.go`. C++ baseline:
`cpp/core/space_ledger.{hpp,cpp}`, `cpp/core/space_loop.{hpp,cpp}`,
`cpp/core/space_sample.{hpp,cpp}`, `cpp/core/control_server.cpp`,
`cpp/core/commands.cpp`.

The existing C++ port carries the sampler, the pure decisions and the view
writer, and `sync_folders`/`book_folder` of the ledger. It does not carry a
runtime ledger: no admission, no reclaim episode, no trigger/kick, no release
drop and no exhaustion backoff.

## Pieces and commit sequence (5 steps)

### 1. Admission kind and ledger `admit` (including the low-quota fixture rows)

Go:

- `admissionKind` `spaceloop.go:228-239`: `folder` request with
  `flagPairs(argv)["op"] == "create"` is kind `"folder"`, every other request
  `""`.
- `flagPairs` `spaceloop.go:241-263`: leading `-flag value` pairs up to `--`;
  the schema's bool flags (`folder` has `json`) take no value and are `"true"`.
- Ledger construction and triggers: `spaceLedger` fields
  `spaceloop.go:181-218`, `newSpaceLedger` `:222-226`, constants `:45-54`.
- `spaceLedger.reservation` `:269-286` and `reservationCeiling` `:289-291`:
  folder cap (at least 1), else max(default floor, warm tree) capped by the
  ceiling (`25% of MemTotal`).
- `spaceLedger.admit` `:436-492`: reserve/dev before the lock, queue the job,
  record `queuedAfter = episodeStarts`, loop measure/fits under the lock;
  admit only `fits && queue[0] == j && rateOK`; publish and return the job;
  refuse at once on a FUSE mount limit, after an episode queued after this job
  ran every step (`exhaustedSeq > queuedAfter`), at `T = 2*P` (60 s) or on
  context cancellation; refusal text names `space`/`memory`/`FUSE mounts`,
  kind, project, reserve, basis, the failing check and the largest consumers
  (`:466-483`); `kick()` when not fitting (`:485-487`); 250 ms re-measure wake
  (`:488-490`).
- `dequeue` `:494-496`, `folderCreated` `:498-510`, `rateOK` `:420-431`,
  `kick` `:413-418`, `observe` `:631-637`, `publish` `:617-628`.

C++ status on `main`:

- `SpaceLedgerState::reservation` `cpp/core/space_ledger.cpp:89-108`, `sums`
  `:110-129`, `fits` `:131-212`, `healthy` `:214-240`, `short_now` `:242-250`,
  `space_view`/`publish` `:320-474`. These are pure and already match Go's
  decision text.
- No `admission_kind` or `flag_pairs`; `space_ledger.hpp:142-175` explicitly
  excludes the goroutine plumbing (`mu, cond, trigger, running, throttle`) and
  hooks; `space_loop.cpp:62-69` notes "the port has no admit";
  `space_loop.hpp:20-22` notes "A kick has no producer here".

Fix needed:

- `admission_kind(argv)` and `flag_pairs` in `space_ledger.{hpp,cpp}` with
  Go's schema bool table (folder `json`, plus the other schemas' bools).
- Runtime `SpaceLedger` with hooks (`measure`, `dev_of`, `warm`, `folder_cap`,
  `ceiling`, `consumers`, `steps`, `default_reserve`, `state_path`,
  `delegation`), mutex/condition, queue/live by id, `admit`, `dequeue`,
  `folder_created`, `rate_ok`, `kick`/`wait_kick`, `observe`, `publish`, and
  the episode kernel (`running`, `episodes`, `episode_starts`, `exhausted_seq`,
  `exhausted_at`, `throttled`) needed for the refusal decision.
- New Go recorder `tests/record_space_admission.py` plus in-package probe
  `tests/space_admission_probe/space_admission_probe_test.go` (copied into a
  scratch copy of `internal/engine`, as `tests/w9g_probe` does; `internal/` is
  not modified) producing `cpp/tests/goldens/space_admission_go.json`: kind
  rows and low-quota quota-limited sample rows (quota limit/used, folder cap,
  warm tree, default floor, ceiling, fixed consumers, injected reclaim steps).
- C++ test `SpaceAdmission.GoRecordedKindAndAdmitRows` compares every row and
  prints `space-admission rows=<equal>/<total>`.

Go-recorded cases: `TestSpaceReservationRefuses`
`internal/engine/spaceloop_test.go:82-119`, `TestSpaceAdmitAfterReclaim`
`:123-136`, `TestSpaceInodesNamed` `:139-150`, `TestSpaceFuseMountLimit`
`:166-187`, `TestSpaceResumeRate` `:190-206`, `TestSpaceDefaultReservation`
`:210-222`, `TestSpaceMemoryAdmission` `:225-264`, `TestSpaceFolderLifetime`
`:268-289`, `TestSpaceDefaultIsFloor` `:302-315`,
`TestSpaceMemoryThresholdsFromMemory` `:320-340`,
`TestSpaceReservationCeiling` `:344-360`; the new low-quota rows capture exact
Go refusal strings and state transitions.

Existing C++ coverage this piece does not duplicate: `SpaceLedger*`
(`cpp/tests/space_ledger_test.cpp:115-463`) pins the pure decisions and the
`space-view.golden` bytes; `SpaceLoop.*` (`cpp/tests/space_loop_test.cpp:145-484`)
pins `bookFolder`, `sync_folders` publish and the 5 s ticker; `SpaceLoopProbe.OneIterationOnTheFixturesHost`
`:503-545` pins one iteration against the Go W9G probe; `StatusParity.JsonSpaceGroupIsTheGoKeySet`
`cpp/tests/status_parity_test.cpp:579-615` pins the status `space` group keys;
`SpaceSample.*` pins the sampler including quota headroom
(`cpp/tests/space_sample_test.cpp:456-622`).

### 2. Reclaim episode steps in order

Go:

- `reclaimStep` `spaceloop.go:175-179`.
- `episode` `spaceloop.go:639-684`: single-run guard `running`; increments
  `episodeStarts`; for each step in order measure, lock sample, check
  `healthy`, stop on HIGH or context done, record free before, run the step,
  measure after, log `reclaim step` (`step`, `free_before`, `free_after`,
  `error`); final measure, `healthy` OR, clear `running`, increment
  `episodes`, set `exhaustedSeq`/`exhaustedAt` when HIGH was not reached,
  otherwise set `throttled` and clear `admittedAt` when the queue is not
  empty, broadcast, log `reclaim finished` (`reached_high`, `steps_run`,
  `free`, `mem_headroom`, `psi_mem_avg10`).
- `spaceSteps` `spaceloop.go:1006-1026`: the `garbage` step dials the
  snapshotter and runs `sweep(ctx, cfg, sn, nil, true, false, nil)`; errors
  are joined.
- `firstFree` `:686-691`, `errString` `:693-698`, `startSpaceLoop` sets steps
  at `:1057`.

C++ status on `main`: no `ReclaimStep` type, no `space_steps`, no `episode`;
`SpaceLoopState::running`/`episodes` (`cpp/core/space_loop.hpp:79-84`) are
never changed; `SpaceLoopRunner::run` `cpp/core/space_loop.cpp:204-246` only
samples/observes/publishes and never reclaims; the `garbage` sweep step has no
C++ port in this file.

Fix needed: port the step list and episode loop, wire the C++ sweep command
through the snapshotter client as Go's `sweep` call does, log the two Go
records, and invoke the episode from the loop when the sample is short.

Go-recorded cases: `TestSpaceReclaimOrder` `spaceloop_test.go:64-75` (first
step suffices, second never runs), `TestSpaceReservationRefuses` `:106-108`
(`folders` step ran before refusal), `TestSpaceAdmitAfterReclaim` `:123-136`;
new rows with ordered fake steps and free deltas in the admission recorder.

### 3. Trigger/kick and request admission

Go:

- `spaceLedger.trigger` `spaceloop.go:210`, `kick` `:413-418`, loop select
  `:700-729` (`ctx.Done`, 5 s `ticker.C`, `l.trigger`); `kicked` flag and
  immediate `episode` when the sample is short.
- Admission kick from `admit` `:485-487`.
- Daemon request path: `theLedger = startSpaceLoop(...)`
  `daemon.go:849`; `kind := admissionKind(req.Argv)`,
  `theLedger.admit(ctx, kind, flags["project"], flags["id"])`
  `daemon.go:1254-1266`, refusal logged `client request refused: space` and
  replied exit `exitTempfail` (75); `jobEnded`/`folderCreated`
  `daemon.go:1301-1307,1364`.

C++ status on `main`: `SpaceLoopRunner` has only `wake_` for stop and publish
(`cpp/core/space_loop.hpp:139-143`); no trigger channel; comment
`space_loop.hpp:20-22` says no producer; `control_server.cpp:3988` starts the
runner and `:4006` wires only `sync_folders`; `handle_connection`
`control_server.cpp:1216-1618` has no ledger pointer and no admission call.

Fix needed: add the cap-1 trigger to the runtime ledger, add the select
between ticker/trigger/stop in `SpaceLoopRunner::run`, kick on `!fits`, call
`admission_kind` and `admit` in `handle_connection` before spawning the
request supervisor, reply 75 with the refusal text and log the Go record, and
call `folder_created` when the request ends.

Go-recorded cases: `TestSpaceAdmitAfterReclaim` (kick triggers the episode),
`TestSpaceReservationRefuses` (`reclaimOnTrigger`), `TestSpaceFuseMountLimit`
(no reclaim for a final FUSE refusal); a Go daemon low-quota `folder -op
create` refusal recorded through the existing request recorder pattern
(`tests/record_*`).

### 4. Post-reply `dropFolder` and job lifetime

Go:

- `spaceLedger.dropFolder` `spaceloop.go:512-523`: under the lock delete every
  live job with `kind == "folder" && key == id && created`, broadcast,
  unlock, publish.
- Daemon post-reply phase `daemon.go:1379-1383`: after `flushAudit()`, on
  `folder -op release`, exit 0 and a live ledger, `dropFolder(flags["id"])`.
- `folderCreated` `spaceloop.go:498-510` ends a create: `created = true` on
  success, delete from live on failure.

C++ status on `main`: `SpaceLedgerState` is a plain state value; removal from
`live` exists only inside `SpaceLoopRunner::sync_folders`
(`cpp/core/space_loop.cpp:126-197`) for reaped records; `handle_connection`
post-reply actions `cpp/core/control_server.cpp:1594-1616` flush the audit log
but have no `drop_folder` and no `folder_created` call.

Fix needed: add `drop_folder(id)` to the runtime ledger (broadcast and
publish), add `folder_created` to the request end path, and call `drop_folder`
after the reply/audit flush on a successful release.

Go-recorded cases: `TestSpaceFolderLifetime` `spaceloop_test.go:268-289`
(after `dropFolder("a")` one booking remains; failed create releases at
once); new recorder rows with release actions and a daemon post-reply
recording.

### 5. Exhaustion, backoff and idle retry

Go:

- Constants `spaceloop.go:45-54`: `S=5s`, `P=30s`, `T=2*P`, `k=4`.
- `exhaustedSeq`, `exhaustedAt`, `throttled`, `admittedAt`: struct fields
  `:212-217`; admit refusal at once when `exhaustedSeq > queuedAfter` `:464-467`;
  `rateOK` `:420-431` (at most `resumePerPeriod` admissions per `P` once
  throttled); 250 ms re-measure `:488-490`.
- Episode outcome `:674-679`: not reached sets `exhaustedSeq = episodeStarts`
  and `exhaustedAt`; reached with a non-empty queue sets `throttled` and
  clears `admittedAt`.
- Loop idle suppression `:720-727`: after an exhausted episode the sampler
  alone retries once per `P`, only while `!kicked`, `exhaustedAt` is within
  `P`, and the queue is empty.

C++ status on `main`: none of these fields or decisions exist;
`space_loop_once` returns `short_now` only (`cpp/core/space_loop.cpp:248-263`);
ticker tests `space_loop_test.cpp:385-484` pin cadence only, not throttle or
idle retry.

Fix needed: port the exhaustion sequence/deadline and `rateOK` throttle (the
admit loop already uses them once present), plus the idle suppression in the
sampler loop; expose the Go refusal for memory (`admission refused (memory)`)
and PSI cases.

Go-recorded cases: `TestSpaceResumeRate` `spaceloop_test.go:190-206`,
`TestSpaceReservationRefuses` `:82-119` (third job refused only once reclaim
ran every step), `TestSpaceMemoryAdmission` `:225-264` (memory and PSI
refusals), `TestSpaceAdmitAfterReclaim` `:123-136`; recorder rows for the
exhausted refusal and throttle state.

## What existing C++ tests already pin

- `SpaceLoop.*` (`cpp/tests/space_loop_test.cpp`): start booking from folder
  records (`:145`), `sync_folders` removal and immediate publish (`:171`,
  `:187`), delegation sentence (`:217`), one iteration view keys/values and
  `at` (`:227`, `:273`), status round trip (`:300`), float/parse rules
  (`:342`, `:350`), ticker cadence and overrun coalescing (`:385`, `:447`),
  and the testhooks W9G Go-fixture probe (`:503`). It pins no admission,
  episode, trigger, release or exhaustion behavior.
- `SpaceLedger.*` (`cpp/tests/space_ledger_test.cpp`): thresholds, reservation
  floor/ceiling, saturating sums, pure `fits`/`healthy`/`short` decisions and
  the published view golden. It constructs `live`/`queue` by hand instead of
  calling `admit`.
- `StatusParity.*` (`cpp/tests/status_parity_test.cpp`): the `space` group's
  Go key set (`:579`) and the `user_quota=required` status reply (`:617`);
  neither drives ledger admission.
- `ControlServer.*` (`cpp/tests/control_corpus_test.cpp`): only
  `SupervisorReportUsesOneBoundedReadFormat` (`:1274`). Neighbor tests pin
  schema/refusal framing (`ControlCorpus.RefusalsMatchGoldensAndAllowedRequestsAreFramed`
  `:1168`) and audit records (`ControlAudit.*`), but no request reaches
  `admission_kind`, `admit`, `folder_created` or `drop_folder`.
