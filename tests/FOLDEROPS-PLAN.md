# Folder request-command port plan

## Scope and oracle

`internal/engine/folder.go:folderCommand` is the service-side command that a
validated control request runs. The daemon supplies the peer uid through
`BUILD_SNAPSHOTTER_PEER_UID`; `folderAllowed` permits the service uid or the
record owner. The client-only operations are `create`, `release`, `ls`,
`rechain`, `status`, `undelete`, `lease`, and `unlease`. The service-only
operations are `recover`, `shadow`, and `tick`: the daemon never accepts them
from a peer.

For every step, expected wire reply, stdout, stderr/audit sequence, record and
journal files must be captured from a Go daemon and compared to the C++ control
server on the same fixture. A test must prove the unfixed C++ behaviour differs
before it accepts a port. Tests must stop their server child by its recorded
PID. FUSE, systemd user-manager, ACL and mount cases require the host; their
non-FUSE refusal and record-format cases remain executable in the ordinary test
fixture.

## Command matrix

| Operation | Go dispatch and behaviour | Existing C++ basis | Port and test step |
| --- | --- | --- | --- |
| `ls` | `folderCommand` -> `folderList`; lists sorted `state/folders/*.json`, filters by owner and optional `-id`, prints `folderView` rows or `{\"folders\":...}` | `load_folder` and `FolderRecord` in `core/journal_folder.*`; `folder_state_dir` and JSON rendering in `core/folder_tick.cpp` | First operation: implement loading, uid filtering and Go-recorded text/JSON output. Pure state-file cases, including malformed/missing records and foreign owners. |
| `status` | `folderCommand` -> `folderStatus`; requires `-id`, loads and authorizes record | `load_folder`, folder record fields, `folder_tick_one` | Add after `ls`; record Go output for git and overlay records. Host-only unit state query must be isolated. |
| `lease` | `folderLeaseCommand`; requires id, owner check, writes lease state and prints optional JSON | `core/folder_lease.*`, journal `FolderLease`, `live_lease_holder` | Port wire operation and Go golden cases for acquire/refuse/renewal. `/proc` liveness is host-dependent. |
| `unlease` | `folderUnleaseCommand`; requires id and holder identity, removes or refuses lease | `core/folder_lease.*`, journal persistence | Port beside `lease`; compare record and refusal texts. `/proc` identity cases are host-dependent. |
| `undelete` | `folderUndeleteCommand`; requires id and path arguments, schedules/runs the undelete job | folder lifecycle and overlay-folder primitives; no control command dispatch | Port only after request-command job runner exists; FUSE/mount and systemd job paths host-only. |
| `rechain` | `folderRechain`; authorizes, validates published ancestry and snapshots, journals, runs job, commits/replays | `core/folder_rechain.*`, `folder_restore_*`, `folder_lifecycle.*` | Add a request wrapper after `ls/status/lease`; non-job validation and journal golden tests first, job/mount integration host-only. |
| `create` | `folderCreate`; peer uid owns record, validates project/base, writes create journal, creates view, prepares then mounts | `folder_create`, `overlay_prepare`, `folder_lifecycle.*`, `folder_fuse.*`, project/snapshot APIs | Add only after dispatch can load project and snapshot service. Refusal tests without FUSE first; successful create requires host FUSE, systemd and snapshot fixture. |
| `release` | `folderRelease`; owner check, live-lease refusal, stops mounts, takes shadow for git, removes record/store, prints `released <id>` | `folder_release`, `finish_remove`, `folder_shadow.*`, `reaper.*` | Add after create and agent-channel lifecycle. Refusal/no-mount record cases first; successful release is host-only. |
| `recover` | service-only `folderRecover`; resumes create/remove/restore/rechain journals, defers busy folders | `recover_folder_journals`, `recover_restore`, restore/rechain modules | Expose only to daemon recovery runner, not peer schema. Extend `DaemonRecovery` Go parity tests. |
| `shadow` | service-only `folderShadowCommand`; takes/records a folder shadow | `core/folder_shadow.*`, `LifecycleWorld::take_shadow` | Expose only to daemon pass/job caller. Host git and mount fixture required for full success. |
| `tick` | service-only `folderTick`; visits records, shadows/reaps/restores and prints JSON reports | `folder_tick`, `folder_tick_one`, `reaper.*` | Add daemon folder-pass runner only after command dispatch exists; pure record ticks testable, shadow/reap/mount cases host-only. |

## Reachability inventory

`folderCommand` has these branches after parse/admission: `create`, `release`,
`lease`, `unlease`, `rechain`, `recover`, `shadow`, `tick`, `status`,
`undelete`, and the default `ls`. The following paths can run on the ordinary
fixture because they return before a systemd/FUSE action: all parse, missing
record, ownership and id/path refusals; lease acquire, holder-liveness and
live-holder conflicts; unlease no-lease, wrong-holder and successful record
removal; release live-lease refusal; create validation, duplicate id, missing
project and pathless-project refusals; and empty recovery. `status` and `ls`
construct `folderView`, whose unit-state query needs the user manager even for
an otherwise pure record. Rechain reaches the snapshot store after admission;
undelete stops a unit before its job; successful create/release and non-empty
recovery need their corresponding mount/job/snapshot state. `shadow` and
`tick` dispatch to the shadow/reaper machinery.

## Cross-cutting order

1. Replace the current C++ `request_main` `folder` branch, which accepts only
   `-op ls` and returns no output, with a command dispatcher that enforces the
   Go operation and service-only boundary.
2. Land `ls` with Go-recorded control-server tests. It requires no FUSE or
   systemd and establishes config/uid/record/output plumbing.
3. Land `status`, then `lease` and `unlease`, each with a Go fixture and
   negative ownership cases.
4. Land `rechain`, `undelete`, `create` and `release` only as their already
   ported core routines can be driven without inventing an alternate job
   mechanism. Keep host-required success coverage explicitly separated.
5. Connect `recover`, `shadow` and `tick` exclusively from daemon maintenance.
   Only then add the post-reply stage pass: successful `folder` requests except
   `ls` enqueue one coalesced pass; successful `create`/`release` synchronize
   agent channels; every admitted request triggers the reaper.

The next implementation operation is `ls`.
