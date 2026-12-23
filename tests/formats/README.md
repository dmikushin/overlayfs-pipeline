# tests/formats

The format corpus: on-disk formats the Go Workspace service (`internal/engine`) writes, recorded as goldens so a port can be checked against the bytes and field names the Go writers emit today. Ruling R10: a port keeps every JSON field name and every file name.

The test is `internal/engine/format_corpus_test.go` (extra cases in `format_corpus_more_test.go`).

    GO111MODULE=on BUILD_SNAPSHOTTER_CONTROL=/dev/null go test -tags testhooks ./internal/engine -run FormatCorpus -count=1
    GO111MODULE=on BUILD_SNAPSHOTTER_CONTROL=/dev/null go test ./internal/engine -run FormatCorpus -count=1
    FORMAT_CORPUS_UPDATE=1 go test -tags testhooks ./internal/engine -run FormatCorpus

`-tags testhooks` is not required to check the goldens, and it does not stamp snapshot `created`/`updated`. Those two keys are `time.Now()` inside `finishCreateLocked` in both builds; the golden replaces them by JSON key. The tag is required to record `store-id-pending.golden` (`killPoint` is a no-op without it) and to assert that `resetBoot` wrote `BUILD_SNAPSHOTTER_TEST_BOOT_ID` verbatim.

## How a golden is read

Each `<name>.golden` is compared whole, header included. The header names the path, the writer, `source real-writer` or `source hand-built`, and only the placeholders that record actually uses. The bytes after the last header line are what the writer emitted, with those placeholders substituted. A case-input value is not in that set, so a sha256 or a timestamp the case passed in is pinned exactly.

`/corpus` stands for the case's temp directory. The mount directory lies inside that directory, so mount paths appear as `/corpus/...` too. `/mount-base` is unused by the current cases.

## The table

`source` is who produced the body. `real-writer` means the production function wrote the file. `hand-built` means the test built the value and the writer's marshal wrote it; those rows are also in Gaps.

| golden | path pattern | writer | source | encoding | volatile keys |
|---|---|---|---|---|---|
| snapshot-metadata-empty.golden | `<root>/metadata.db` | `saveMeta` via `openMeta` | real-writer | one JSON object, `\n` | none |
| snapshot-metadata.golden | `<root>/metadata.db` | `Prepare` / `Commit` / `View` via `saveMeta` | real-writer | one JSON object, `\n` | `created`, `updated` -> `<volatile:unixns>` |
| snapshot-metadata-txn.golden | `<root>/metadata.db` | `saveMeta` of a test-built `txnRec` | hand-built | one JSON object, `\n` | `created`, `updated` on the settled snaps |
| snapshot-metadata-txn-remove.golden | `<root>/metadata.db` | as above, remove side | hand-built | one JSON object, `\n` | none in this document (`snaps` is null) |
| overlay-versions.golden | `<projects>/<name>.overlay/versions.json` | `saveOverlayVersions` | real-writer | `MarshalIndent`, `\n` | none; `sha256` is the case input, pinned whole |
| folder-record.golden | `<state>/folders/<id>.json` | `saveFolder` | real-writer | `MarshalIndent`, `\n` | none; times and stamps are case inputs |
| folder-record-minimal.golden | same | `saveFolder` | real-writer | same | none; omitempty fields absent |
| folder-record-overlay.golden | same | `saveFolder` | real-writer | same | none; `snapshot`, `snapshot_error`, `pending.dir` |
| folder-create-journal.golden | `<state>/folders/<id>.create` | `saveCreateJournal` | real-writer | `json.Marshal`, `\n` | none |
| folder-remove-journal.golden | `<state>/folders/<id>.remove` | `removeFolder` (journal write; cancelled context stops `folderJob` before a unit) | real-writer | `json.Marshal`, `\n` | none |
| folder-rechain-journal.golden | `<state>/folders/<id>.rechain` | `saveJournal` | real-writer | `json.Marshal`, `\n` | none (`started` is a case input) |
| folder-rechain-journal-minimal.golden | same | `saveJournal` | real-writer | same | none; `lowers` absent |
| folder-restore-journal.golden | `<state>/folders/<id>.restore` | `saveRestoreJournal` | real-writer | `json.Marshal`, `\n` | none |
| folder-restore-journal-restored.golden | same | `saveRestoreJournal` | real-writer | same | none |
| project-state.golden | `<projects>/<name>.json` | `saveState` | real-writer | `json.Marshal`, `\n` | none |
| project-state-minimal.golden | same | `saveState` | real-writer | same | none; `owner` and `kind` absent |
| purge-journal.golden | `<state>/purges/<name>.json` | `writePurgeJournal` | real-writer | `json.Marshal`, `\n` | none; paths rewritten to `/corpus` |
| up-journal.golden | `<state>/ups/<name>.json` | `beginUpJournal` | real-writer | `json.Marshal`, `\n` | `pid` |
| release-journal.golden | `<state>/releases/<name>` | `beginRelease` | real-writer | text `down\n` | none |
| store-id.golden | `<root>/.store-id` | `writeStoreID` | real-writer | 32 lowercase hex, `\n` | whole line `<volatile:random>` |
| store-id-recorded.golden | `<state>/store-id` | `writeStoreID` | real-writer | same | whole line `<volatile:random>` |
| store-id-pending.golden | `<state>/store-id.pending` | `writeStoreID`, killed at `storeid-pending` | real-writer | same | whole line `<volatile:random>`; see Gaps |
| boot-id.golden | `<state>/boot-id` | `resetBoot` | real-writer | one line, `\n` | whole line `<volatile:boot_id>` |
| admission-counter-after-1..10.golden | `<state>/admissions` | `countAdmission` | real-writer | decimal, `\n` | none |
| audit-log.golden | `<log_file>` | `setupLogging` JSON handler; `dropNote` from the sink | real-writer | JSON lines | `time`, `pid`, `invocation`, `request`, `ref` |
| store-losses.golden | `<state>/store-losses.jsonl` | `appendLoss` | real-writer | JSON lines | none; times and ids are case inputs |
| daemon-record.golden | `<state>/daemon.json` | `writeDaemonRecord` | real-writer | `json.Marshal`, `\n` | `pid`, `started`, `release` |
| format-version.golden | `<state>/format_version` | `migrateState` | real-writer | decimal, `\n` | none (`1`) |
| format-migrations.golden | `<state>/format_migrations.log` | `journalFormat` | real-writer | one text line | leading clock and `release=` |
| restore-state.golden | `<state>/restore/<name>.json` | `persistRestore` | real-writer | `json.Marshal`, `\n` | none; times are case inputs |
| runtime-state.golden | `<state>/runtime/<name>.json` | `showRuntime` | real-writer | `json.Marshal`, `\n` | `time` |
| up-marker.golden | `<state>/runtime/<name>.up.json` | `upLockWithin` | real-writer | `json.Marshal`, `\n` | `pid`, `since`; `what` is the case input |
| adopt-pending.golden | `<state>/store-adopt-pending` | `recoverStore` | real-writer | RFC3339, space, 32 hex, `\n` | clock and random |
| project-claim.golden | `<projects>/<name>.claim` | `claim` | real-writer | JSON array, no trailing newline | none; the path is rewritten to `/corpus` |
| publication-head.golden | `<state>/head` | `publishHead` | real-writer | name, `\n` | none |
| space-view.golden | `<state>/space.json` | `spaceLedger.publish` | real-writer | `json.Marshal`, `\n` | `at`; other numbers are the case's sample |
| workspace-record.golden | `$XDG_STATE_HOME/overlayfs-pipeline/workspaces/<name>.json` | `saveWorkspaceRecord` | real-writer | encoder indent `" "`, `\n` | none |
| archive-journal.golden | `<state>/archives/<id>.json` | `beginArchive` | real-writer | `json.Marshal`, `\n` | none; path rewritten to `/corpus` |
| audit-dropped.golden | `<state>/.reserve/audit-dropped` | `auditDrops.update` | real-writer | 4096-byte preallocated file; first 32 bytes are `%-31d\n` | none |
| argv-log.golden | `<log_file>` with `-argv.jsonl` | `argvSink.write` | real-writer | one JSON line, `\n` | `time`, `request`, `ref`; the argv list is pinned, including the secret the audit log redacts |
| git-head.golden | `<private>/<project>/folders/<id>.git/HEAD` | `buildFolderRepo` | real-writer | oid, `\n` | none; the oid is the case's commit |
| git-config.golden | `<private>/<project>/folders/<id>.git/config` | `sanitizeFolderRepo` via `buildFolderRepo` | real-writer | git config text | none; `hooksPath` rewritten to `/corpus` |
| git-alternates.golden | `<private>/<project>/folders/<id>.git/objects/info/alternates` | `sanitizeFolderRepo` via `buildFolderRepo` | real-writer | one absolute objects path, `\n` | none (`/git-store/objects`) |
| folder-gitdir.golden | `<store>/upper/.git` | `buildFolderRepo` | real-writer | `gitdir: ` path `\n` | none; the path rewritten to `/corpus` |
| folder-head.golden | `<private>/<project>/shadows/<id>.git/overlayfs-pipeline-folder-head` | `deliverClientPack` | real-writer | one oid, `\n` | none; the oid is the case's commit |

Folder record fields (optional ones `omitempty` drops; the minimal golden shows the drop): `id`, `project`, `owner_uid`, `owner_gid`, `kind`, `generation`, `lowers`, `view`, `views`, `mount`, `parent`, `path_in_container`, `store`, `max_upper_bytes`, `trash_max_bytes`, `created`, `build_dirs`, `ignored_work`, `pending`, `lost`, `restored`, `snapshot`, `snapshot_error`, `lease`, `git` and the nested parts `git` carries (`base`, `gen_commit`, `head`, `materialized`, `conflicts`, `sent_objects`, `repo`, `repo_parent`, `repo_mount`, `empty_hooks`, `canonical`, `rechains`, `cleaned`, `shadow`, `shadow_refused`, `waiting`, `waiting_rechain`).

Audit log fields: `time`, `level`, `msg`, `component`, `op`, `request`, `invocation`, `pid`, then the record's attributes. `argv` in the audit log is the redacted group `{command, args, ref}`, not the command line. The full line is `argv-log.golden`. The first audit line is the sink's drop note (`audit_dropped_before`) when the counter was non-zero before the batch.

A nil Go slice marshals as `null` (`snaps` in snapshot-metadata-empty). An empty literal slice marshals as `[]`.

## Gaps

A golden listed here is either hand-built (the test assembled the value; the writer only marshaled it) or not produced by a release-build run. The test allows a listed golden to also be produced.

- snapshot-metadata-txn.golden: the in-flight document is what a SIGKILL inside `writeAtomic` (`BUILD_SNAPSHOTTER_TEST_KILL_AT=atomic-temp:<base>`) leaves. The case builds `txnRec` the way `finishCreateLocked` does and writes it with `saveMeta`. The bytes are the writer's marshal of a test-built value.
- snapshot-metadata-txn-remove.golden: the same, for the remove side.
- store-id-pending.golden: `writeStoreID` writes this file and removes it before it returns. The tagged build interrupts it at `killPoint("storeid-pending")`. A release build's `killPoint` is a no-op, so that run skips the case. The line shape is the same as `store-id.golden`.

## Excluded

No golden. Each line is a writer the review named that this corpus does not drive, and why.

- overlay seeded marker (`<projects>/<name>.overlay/<N>.seeded`, `overlaySeed`): the marker write is after a sandboxed extract (`engine` binary, `dial` to a snapshotter). This corpus does not start a snapshotter and does not contact the live service. The case is not hand-built.
- pid file (`<control>.pid`, `daemon.go` serve): written only after the control listener is bound. Starting the daemon is not this corpus.
- handover record (`<control>.handover`, `daemon.go` handover goroutine): written only by that goroutine, as `json.Marshal` of `handoverRecord`. Not reachable without a handover.
- paused file (`<state>/paused`, `main.go` pause case): the write is inline in command dispatch (`writeAtomic` of `reason+"\n"`), which also opens the audit log and reads process-global flags. Not a function the corpus calls.
- git HEAD: recorded as `git-head.golden` by `buildFolderRepo` (the engine writes the base, git's `symbolic-ref` is still not a corpus writer).
- git config: recorded as `git-config.golden` by `sanitizeFolderRepo` (`folderRepoConfig`).
- git alternates: recorded as `git-alternates.golden` (`/git-store/objects` plus a newline).
- rechain marker: no writer of that name in `internal/engine`. The rechain journal is `folder-rechain-journal.golden`. `plan.json` is written by the rechain job (`folder_rechain_go.go`), which needs a repository and is not driven here.
- request transcripts (`<log_dir>/requests/<id>.log`): `transcript.write` copies the client's stdout. The body is not an engine field schema. The only engine-authored line is the truncation note in `transcript.close`.
