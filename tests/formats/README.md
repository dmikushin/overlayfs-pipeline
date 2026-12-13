# tests/formats

The format corpus: every on-disk file format the Go Workspace service (engine
package `internal/engine`) writes, produced by the real writer functions and
recorded as a golden so a port in another language can be checked for
byte-for-byte (or field-for-field) equality with what the engine writes today.
Ruling R10: a port keeps every JSON field name and every file name; these
goldens are that contract.

The test is `internal/engine/format_corpus_test.go`.

    go test -tags testhooks ./internal/engine -run FormatCorpus -count=1
    FORMAT_CORPUS_UPDATE=1 go test -tags testhooks ./internal/engine -run FormatCorpus   # re-record

`-tags testhooks` is not needed to check; it is needed to re-record the
snapshot store's `created`/`updated` from fixed times (below).

## How a golden is read

Each `<name>.golden` starts with `#` comment lines naming the case, the path
pattern, the writer and every volatile-field rule; the bytes the engine wrote
(after normalization) follow and end the file. A check compares the bytes
after the header's last line with what a fresh run of the writer produced, so
the header can be edited freely but the body must be exactly what the engine
writes.

## Volatile fields and their normalization

The writers take these values from the engine's clock, from randomness or from
the process; a golden records a placeholder in their place:

| placeholder | stands for | the bytes on disk hold |
|---|---|---|
| `<volatile:clock>` | `time.Now().UTC()` as RFC3339Nano, `%d` unix ns where the writer stores ns, `%s` of a time | any RFC3339Nano `...Z` timestamp |
| `<volatile:clock_offset>` | the same in the host's zone | any RFC3339Nano with a `+hh:mm` offset |
| `<volatile:unixns>` | a `time.Now()` unix-nanosecond count (folder lease `renewed`, shadow `stamp`, waiting `stamp`, `snapRec.created`/`updated`) | any 18- or 19-digit number from 1700000000000000000 |
| `<volatile:unixseconds>` | a unix-second count | any 10-digit number from 1700000000 |
| `<volatile:random>` | `newID()`: 32 lowercase hex (store id, store id pending, seed marker's sha256 source is NOT volatile: those cases pass the value in) | any 32 lowercase hex run, plus a 1-6 hex suffix where the name keeps one |
| `<volatile:short_id>` | `newID()[:12]`: the audit log's `invocation` and `request`; also lease labels and git refs cut to 12 hex | any 12-hex run outside the stand-in boot id |
| `<volatile:pid>` | `os.Getpid()` written as `"pid":N` | any `"pid":N` |
| `/corpus` | the case's `t.TempDir()` | the case's directory on disk |
| `/mount-base` | `cfg.foldersDir()`, `/run/<name>-folders` in production | the case's mount directory on disk |

The stand-in boot id of the boot-id case is `4f0b7c3e-0000-4000-8000-000000000000`;
the boot id is read from `/proc/sys/kernel/random/boot_id`, and the case passes
that value, so the golden shows it whole.

## The table

One row per golden. "Optional" marks the fields `omitempty` drops; the
`*-minimal` goldens show that drop.

| golden | path pattern | writer | encoding | fields (optional in *italic*) | volatile normalization |
|---|---|---|---|---|---|
| snapshot-metadata-empty.golden | `<root>/metadata.db` | `internal/engine/snapstore.go:363` `saveMeta`, via `snapstore.go:209` `openMeta` | one JSON object, one line, `\n` | `version`:int, `next`:int, `snaps`:null | none |
| snapshot-metadata.golden | `<root>/metadata.db` | `internal/engine/snapstore.go:363` `saveMeta`, via `snapstore.go:425` `Prepare`, `:519` `Commit`, `:473` `View` | one JSON object, one line, `\n` | `version`:int, `next`:int, `snaps`:[ `id`:string, `name`:string, `parent`:string, `kind`:"view"\|"active"\|"committed", `size`:int64, `inodes`:int64, `created`:int64 ns, `updated`:int64 ns ] | `created`/`updated` become `<volatile:unixns>` in a release build; under `-tags testhooks` they are fixed |
| snapshot-metadata-txn.golden | `<root>/metadata.db` | `internal/engine/snapstore.go:363` `saveMeta` with `snapstore.go:158` `txnRec`, as `snapstore_txn.go:183` sets it | one JSON object, one line | the `snaps` fields plus `txn`:{ `op`:"create"\|"remove", `id`:string, *`name`:string*, *`parent`:string*, *`kind`:string* } | as above; the `txn` is built in the test (see Gaps) |
| snapshot-metadata-txn-remove.golden | `<root>/metadata.db` | as above, the remove side (`snapstore_txn.go:246`) | one JSON object, one line | `snaps`:null, `txn`:{`op`:"remove", `id`} | same |
| overlay-versions.golden | `<projects>/<name>.overlay/versions.json` | `internal/engine/overlay_base.go:124` `saveOverlayVersions` | JSON, `MarshalIndent("", " ")`, one key per line as `" n"`, `\n` at end | `versions`:[ `n`:int, `key`:string, `sha256`:string, `bytes`:int64 ] | none (the sha256 is a case input) |
| overlay-seeded-marker.golden | `<projects>/<name>.overlay/<N>.seeded` | `internal/engine/overlay_base.go:610` `overlaySeed` | text: lowercase hex sha256, `\n` | one line: the tar's sha256 | none (case input) |
| folder-record.golden | `<state>/folders/<id>.json` | `internal/engine/folder.go:268` `saveFolder` | JSON, `MarshalIndent("", " ")`, `\n` at end | `id`, `project`:string, `owner_uid`, `owner_gid`:int, *`kind`:string*, `generation`:string, `lowers`:[]string, `view`:string, `views`:int, `mount`, `parent`, `path_in_container`, `store`:string, `max_upper_bytes`, `trash_max_bytes`:uint64, `created`:string, *`build_dirs`, `ignored_work`:[]string*, *`pending`*:{`op`, *`paths`*, *`base`*, *`old_base`*, *`new_lowers`*}, *`lost`*:{`at`, `reason`, `store`}, *`restored`*:{`at`, `shadow`, `shadow_taken`, `old_base`, `base`, `head`, `written`, *`conflicts`*, `kept`, `lost`}, *`lease`*:{`pid`, `start`, `uid`, *`label`*, `at`, `renewed`}, `git`:{ `base`, `gen_commit`, `head`, *`materialized`, `conflicts`, `sent_objects`*, `repo`, `repo_parent`, `repo_mount`, `empty_hooks`, `canonical`, `rechains`, *`cleaned`*:{`base`, `files`, `bytes`}, *`shadow`*:{`commit`, `taken`, `checked`, `stamp`, `clean`, *`ignored_work`, `git_work`, `gitstate`, `bytes`*}, *`shadow_refused`*:{`at`, `bytes`, `cap`, `reason`}, *`waiting`, `waiting_rechain`*:{`at`, `reason`, *`stamp`*, *`base`*} } | timestamps -> `<volatile:clock>`, stamps -> `<volatile:unixns>`, temp dir -> `/corpus`, mount dir -> `/mount-base` |
| folder-record-minimal.golden | `<state>/folders/<id>.json` | as above | as above | the required set only; `git` carries no optional part | same |
| folder-create-journal.golden | `<state>/folders/<id>.create` | `internal/engine/folder.go:892` `saveCreateJournal` | JSON, `json.Marshal`, one line, `\n` | a `folderRecord` as planned (no `pending`) | as folder-record |
| folder-remove-journal.golden | `<state>/folders/<id>.remove` | `internal/engine/folder_shadow.go:687` `removeFolder` (its journal write) | JSON, `json.Marshal`, one line, `\n` | a `folderRecord` as removed | as folder-record |
| folder-rechain-journal.golden | `<state>/folders/<id>.rechain` | `internal/engine/folder.go:1321` `saveJournal` | JSON, `json.Marshal`, one line, `\n` | `base`, `old_base`, `generation`, `view`, `old_view`:string, *`lowers`:[]string*, `started`:string | `started` -> `<volatile:clock>` where the clock wrote it |
| folder-rechain-journal-minimal.golden | as above | as above | as above | no `lowers` | as above |
| folder-restore-journal.golden | `<state>/folders/<id>.restore` | `internal/engine/folder_shadow.go:761` `saveRestoreJournal` | JSON, `json.Marshal`, one line, `\n` | `why`:string, *`restored`:folderRestored* | as folder-record |
| folder-restore-journal-restored.golden | as above | as above | as above | `why`, `restored` present | as above |
| project-state.golden | `<projects>/<name>.json` | `internal/engine/project.go:490` `saveState` | JSON, `json.Marshal`, one line, `\n` | `file`:string, `epoch`:int, `down`:bool, *`owner`:int*, *`kind`:string* | none |
| project-state-minimal.golden | as above | as above | as above | `file`, `epoch`, `down` only | none |
| purge-journal.golden | `<state>/purges/<name>.json` | `internal/engine/journal.go:80` `writePurgeJournal` | JSON, `json.Marshal`, one line, `\n` | `project`:string, `paths`:[]string | temp dir -> `/corpus` |
| up-journal.golden | `<state>/ups/<name>.json` | `internal/engine/journal.go:166` `beginUpJournal` | JSON, `json.Marshal` of a map: keys sorted, one line, `\n` | `paths`:[]string, `pid`:int, `project`:string | `pid` -> `<volatile:pid>`, temp dir -> `/corpus` |
| release-journal.golden | `<state>/releases/<name>` | `internal/engine/journal.go:351` `beginRelease` | text | one line: `down` | none |
| store-id.golden | `<root>/.store-id` | `internal/engine/storeloss.go:73` `writeStoreID` | text: 32 lowercase hex, `\n` | one line: the store's id | none (case input) |
| store-id-recorded.golden | `<state>/store-id` | as above | as above | one line: the recorded id | none (case input) |
| store-id-pending.golden | `<state>/store-id.pending` | `internal/engine/storeloss.go:73` `writeStoreID` (its first write) | as above | one line: the pending id | none (case input) |
| boot-id.golden | `<state>/boot-id` | `internal/engine/storeloss.go:270` `resetBoot` | text: a boot id (uuid), `\n` | one line: the boot id | none (case input; see above) |
| admission-counter-after-1..10.golden | `<state>/admissions` | `internal/engine/publication.go:127` `countAdmission` | text: `strconv.Itoa((n+1) % maintenance_every)`, `\n` | one line: an int, 0..maintenance_every-1; after admission 1..10 with maintenance_every=10 | none |
| audit-log.golden | `<log_file>` (config `log_file`, default `<state>/audit.jsonl`) | `internal/engine/ops.go:82` `setupLogging` (slog `JSONHandler`), plus `internal/engine/auditbound.go:306` `dropNote` | JSON lines, one record per line, `\n` | `time`:string RFC3339Nano, `level`:"INFO"\|"WARN"\|"ERROR", `msg`:string, `component`:string ("workspaced"), *`op`:string*, *`request`:string*, `invocation`:string, `pid`:int, then the record's attributes: strings, ints, bools as JSON values, errors as strings, `time.Duration` as int ns, `argv`/`args` as `{"command":string,"args":int,"ref":string}`; the drop note: `audit_dropped_before`:int | `time` -> `<volatile:clock_offset>`, `pid` -> `<volatile:pid>`, `request`/`invocation`/`ref` -> `<volatile:short_id>` |
| store-losses.golden | `<state>/store-losses.jsonl` | `internal/engine/storeloss.go:166` `appendLoss` | JSON lines, append-only, `\n` | `time`:string, `cause`:string, `recorded_id`:string, `store_id`:string, `projects`:[]string, *`adoption`:string*, *`observed_time`:string* | none (the case passes the times and ids) |

Absent-slice encoding: a nil Go slice marshals as `null` (`snaps` in
snapshot-metadata-empty); an empty literal slice marshals as `[]`.

## Gaps

What a case cannot drive deterministically, recorded here rather than by an
unreliable golden. A golden named below exists in this directory but is
not produced by a case (the test checks it against the case list), so it is a
hand-written note, not a check. The Gaps section as checked reads: every
`<name>.golden` listed here is a gap, not a case.

- snapshot-metadata-txn-remove.golden: same as snapshot-metadata-txn.golden,
  the remove side.
- snapshot-metadata-txn.golden: the in-flight state is the document a SIGKILL
  inside `writeAtomic` (`BUILD_SNAPSHOTTER_TEST_KILL_AT=atomic-temp:<base>`)
  leaves, which no test can call and wait for; the case builds the document
  with the same `txnRec` the writer marshals and writes it with `saveMeta`.
  The golden is therefore the writer's format with a test-built value.
- The store's `created`/`updated` come from `time.Now()` inside
  `finishCreateLocked` with no seam; in a release build the case normalizes them
  (a golden recorded with `-tags testhooks` holds them fixed).
- `saveFolder` and the folder journals write the record the caller passes: the
  goldens record a record with every nested part set (`folder-record`) and one
  with none (`folder-record-minimal`), which is the contract; which parts the
  service actually sets at each step is the caller's, not the format's.
