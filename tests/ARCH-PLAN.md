# Archive and restore port plan

This plan traces `internal/engine/main.go:529-567` through `archiveSnapshot` and
`restoreSnapshot` in `internal/engine/archive.go`. The Go implementation is the
reference; each step must obtain its expected values from Go before landing.

## Go call graph and C++ inventory

| Go function | Archive / restore use | C++ counterpart on `main` | Status |
| --- | --- | --- | --- |
| `archiveSnapshot` | operator implementation | none | missing |
| `restoreSnapshot` | operator implementation | none | missing |
| `snapshotDepth` | archive resolves flat checkpoint / committed chain | none | missing |
| `chainUsage` | archive and restore admission bound | none | missing |
| `Snapshotter.Stat`, `Usage`, `View`, `Prepare`, `Commit` | snapshot operations | `SnapshotStore::{stat,usage,view,prepare,commit}` in `cpp/core/snapstore.*` | present |
| `newTransient`, `transient.track`, `forget`, `close` | temporary snapshots, mountpoint and exclusive lease | no archive/restore transient owner | missing |
| `acquireLease`, `leasePath`, `probeLease` | transient and restore destination pin; archive recovery | `lease_path` and recovery probing in `overlay_base.*`; generic lock facilities in `lock.*` | partial |
| `lockMaintenance` | shared admission / prepare / commit exclusion | `lock_maintenance` / `gc_lock_maintenance` in `project.*` / `gc_sweep.*`, exclusive only | partial |
| `archiveSpace` | archive output admission | `space_ledger.*`, quota and sampler (`space_sample.*`, `quota.*`); no archive destination check | partial |
| `measure`, `headroom.shortfall` | restore and same-filesystem archive admission | `space_ledger.*`, `space_sample.*`, `quota.*` | partial |
| `backendUsage` | `measure` when backend cap is configured | `backend_usage` in `snapstore.*` | present |
| `Config.forkMounts` | archive view mount translation | no counterpart | missing |
| `execute` | tar inside private mount namespace | mount executor in `mount-worker`; no generic archive/restore caller | partial |
| `fileSHA256` | archive output digest | no counterpart | missing |
| `beginArchive`, `endArchive`, `finishArchives` | archive partial recovery | `journal.*` plus `finish_archives` in `overlay_base.*` | present |
| `publishHead` | restore `--head --expect` CAS | `publication.*` | present |
| `checkName` and CLI flag validation | restore operator validation | general command parsing only; archive/restore dispatch absent | partial |

## Ordered, independently testable steps

1. **Chain resolution and usage accounting.** Port `snapshotDepth` and
   `chainUsage` beside `snapstore.*`, using `SnapshotStore::stat` and `usage`.
   Compare flat-checkpoint selection, invalid checkpoint, non-committed parent,
   missing usage, and signed usage handling against a Go scratch-copy test.
2. **Shared maintenance and transient ownership.** Add a reusable shared
   maintenance acquisition matching `lockMaintenance`, then port transient IDs,
   exclusive leases, mountpoint creation, reverse removal and `forget`. Test
   leases and cleanup against Go without namespaces.
3. **Admission.** Port `headroom.shortfall` consumers needed by archive and
   restore, then `archiveSpace` including same-filesystem versus destination
   `statfs` behavior. Use Go-recorded synthetic measurements and filesystem
   fixtures.
4. **Archive data path.** Add archive command parsing and `archiveSnapshot`:
   view, fork mount translation, tar execution, SHA-256, link publication, and
   existing-output refusal. Reuse the existing archive journal/recovery code.
   This requires a namespace/mount integration test and an unprivileged refusal
   test where namespaces are unavailable.
5. **Restore data path.** Add restore command parsing and `restoreSnapshot`:
   input/name checks, admission, destination lease, prepare, tar extraction,
   commit, optional head CAS, and retained-snapshot-on-CAS-failure output.
   Test non-mount portions directly and run a namespace/mount integration test
   where the sandbox permits it.

The C++ tree already contains the journal recovery foundation; this plan does
not reimplement it.
