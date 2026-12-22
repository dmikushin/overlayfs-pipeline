# SNAPDUR: durability of overlay folders through the fork's snapshot (task #116, slice O4)

Lines are those of the commit that adds this file. "VM" is a throwaway Debian 13 guest; nothing here ran on a host.

## What was there

The task asked to replace a tar of the upper. There is none: neither Go nor the C++ port ever saved an overlay
upper. O4 was a stub (`overlayFolder.Tick`, `RestoreLost`, `Clean` answered "not yet (O4)"), and a release deleted
the upper. The tars in the tree are other things and stay:

| tar | what it holds |
|---|---|
| `archive.go:65,162`, `cpp/core/archive_snapshot.cpp:177`, `restore_snapshot.cpp:70` | the merged view of a committed snapshot (`archive`, `restore`) |
| `overlay_base.go` (`overlaySeed`, `overlayExtract`), `workspace_overlay.go`, `cpp/core/overlay_seed.cpp` | the client's quiescent source directory, an overlay base's version |
| `modules.go`, `cpp/core/modules.cpp`, `tar_writer.cpp` | submodule packs on the wire |

So this slice implements O4 instead of replacing something.

## Blocker outside this repository

**With the pinned fork (65b40a235ced) no folder of the real service can be snapshotted.** `src/snapshot.cpp:take()`
opens the mountpoint as the daemon's uid. The mount is squashed to the client's uid, and the root of the tree has
mode 0700 (the upper's, `folder.go:folderPrepareDirs`), so the open fails:

    root mode 700: {"ok": false, "errno": 13, "error": "open /var/tmp/p/m: Permission denied (os error 13)"}
    root mode 711: {"ok": false, "errno": 13, "error": "open /var/tmp/p/m: Permission denied (os error 13)"}
    root mode 755: {"ok": true, ...}

A wider upper would not do: the client owns the root and can chmod it. The release of a folder whose snapshot fails is
refused, so **this branch must not land before the fork is fixed**. A prototype (stat the mountpoint for the "inside
the mount" test; open it only for `flush_mapped`, and warn when that is denied) passes all three modes, and the
acceptance below passes with it. It leaves a gap: when the open is denied, stores into shared mappings that the kernel
has not written back are not in the snapshot. Untested idea for the gap: `fuse_lowlevel_notify_inval_inode` makes the
kernel write dirty pages back without an open. Ruling R9: the fix is the fork's.

## Steps

| # | Step | Go | C++ | Test |
|---|---|---|---|---|
| 1 | The overlay tree is mounted with `control=<store>/control.sock`; a git folder is not (control= turns the writeback cache and passthrough off) | done: `overlay_snapshot.go:controlOption`, `folder.go:folderMountOptionsWith` | open: `folder_fuse.cpp:224 folder_mount_options` and its three argument builders (`folder_tick.cpp`, `reaper.cpp:mount_of`, `folder_lifecycle.cpp:mount_request_of`) need the kind | `TestControlSocketIsTheOverlayKinds` |
| 2 | Record: `snapshot` of the folder record, `dir` of its pending operation | done: `folder.go:folderRecord`, `folderPending` | open, **first**: `journal_folder.cpp:987` schema, reader, writer. Until then a C++ service that saves a record Go wrote drops `snapshot` | C++: extend the record round trip with a Go-written overlay record |
| 3 | Snapshot job: remove unrecorded leftovers, `fuse-overlayfs --snapshot`, its JSON answer or its reason | done: `overlaySnapshotJob`, `askSnapshot`, `takeOverlaySnapshot` | open: job dispatch `commands.cpp:7286` | `TestOverlaySnapshotOfALiveWriterIsOneInstant`, `...FailuresCarryTheForksReason`, `...StateSettles`, `...HasAStoreNoTimeStampShows` |
| 4 | Schedule: the folder pass (60 s, and its kicks) snapshots an upper that changed | done: `overlayTick`, `folder_shadow.go:folderTickOne` | open: `overlay_folder.cpp:82`, `folder_tick.cpp:353` returns before the pass | `overlaydur_tick_snapshots_once`, `overlaydur_change_takes_another` |
| 5 | Release: final snapshot, stop, compare; again when something wrote in between, refused after 3 | done: `stopOverlayFolder`, `folder.go:folderRelease` | open: `folder_lifecycle.cpp:2874` | `overlaydur_release_*` |
| 6 | Reaper: idle without work -> last snapshot and removed; with work -> kept, not unmounted | done: `overlayClean`, `overlayReap` | open: `reaper.cpp:285 overlay_clean`, `folder_reap_impl` | `TestOverlayCleanIsAnUpperWithoutWork`, `overlaydur_reaper` |
| 7 | A released folder's snapshot is kept in `<private>/<project>/released/<id>.<ns>/{record.json,upper}` until the base is purged | done: `keepReleasedSnapshot`, `journal.go:runPurge` | open: `folder_shadow.cpp:1444 remove_folder`, the purge | `TestOverlaySnapshotRoundTripAfterRelease`, `overlaydur_purge_takes_the_kept_ones` |
| 8 | Store loss: new lowers of the pinned version, the upper by `restore=`; a surviving upper stays; no snapshot -> lost | done: `overlayRestoreLost`, `overlayRestoreJob` | open: `overlay_folder.cpp:84`, `folder_tick.cpp:136,320` (by reading: the recovery at 136 leaves the journal and reports success) | `overlaydur_restore_*` (whole and at the 3 kill points), `overlaydur_store_loss`, `overlaydur_no_snapshot_is_lost` |
| 9 | Ledger: the snapshot is booked like a shadow, at the upper's cap | done: `folder_shadow.go:runFolderPass` | open | `overlaydur_ledger_books_the_snapshot` |
| 10 | Go/C++ parity: record the Go answers of steps 3-8 on one fixture and compare | - | open | the recorders of `tests/record_folder_pass.py` and `tests/record_reaper_go.py` have no overlay folder |

The `overlaydur_*` checks are `tests/folder_acceptance.py --only overlaydur` (real daemon, real units, two users).
C++ order: 2, 1, 3, 4, 5+7, 6, 8, 10. R16 (no kept deviations) is broken between the landing of the Go part and step 10.

## Decisions taken here, for the owner to confirm

- **A kept snapshot pins nothing.** Its base version can be reclaimed once no folder stands on it; `record.json` names
  the version. Pinning would keep every version ever released from in the store, which is RAM.
- **Kept snapshots are never expired** (only the base's purge removes them) and are not in the space ledger.
  `workspace rm --discard` releases like any other release, so what the user discards is kept too.
- **No command brings a released folder back.** The operator mounts `upper` with the fork, or copies from it.
- **Client changes wait during a snapshot** (measured: 46-78 ms for a 64 MiB upper without reflinks).

## Not covered

- A folder mounted before this change has no control socket: its snapshots fail until it is mounted again.
- The socket's path is limited to 107 bytes; a longer `root` makes the mount of overlay folders fail.
- A store loss in the first seconds of a folder, before its first snapshot, marks it lost even if nothing was written.
