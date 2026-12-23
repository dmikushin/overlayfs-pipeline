# SNAPDUR: durability of overlay folders through the fork's snapshot (task #116, slice O4)

Lines are those of the commit that adds this file. "VM" is a throwaway Debian 13 guest; nothing here ran on a host.

## What was there

The task asked to replace a tar of the upper. There is none: neither Go nor the C++ port ever saved an overlay
upper. O4 was a stub (`overlayFolder.Tick`, `RestoreLost`, `Clean` answered "not yet (O4)"). The tars in the tree are other things and stay:

| tar | what it holds |
|---|---|
| `archive.go:65,162`, `cpp/core/archive_snapshot.cpp:177`, `restore_snapshot.cpp:70` | the merged view of a committed snapshot (`archive`, `restore`) |
| `overlay_base.go` (`overlaySeed`, `overlayExtract`), `workspace_overlay.go`, `cpp/core/overlay_seed.cpp` | the client's quiescent source directory, an overlay base's version |
| `modules.go`, `cpp/core/modules.cpp`, `tar_writer.cpp` | submodule packs on the wire |

So this slice implements O4 instead of replacing something.

## The fork this needs

The pin 65b40a235ced opens the mountpoint as the daemon's uid to take a snapshot, which mode 0700 of the tree's root
denies when the mount is squashed to a client's uid, as every folder of the service is (errno 13). With that pin an
overlay folder works and is released, but is lost with the store, and every pass records the failure
(`snapshot_error`). Fixed in the fork by eb5db98d055a, which main pins and the results here were measured with.

    65b40a235ced, root mode 700: {"ok": false, "errno": 13, "error": "open /var/tmp/p/m: Permission denied (os error 13)"}
    eb5db98d055a, root mode 700: {"ok": true, ..., "mapped_flushed": true, "sockets": []}

`mapped_flushed` false (the kernel did not hand over the stores into shared mappings within the fork's bound) still is
a snapshot: it is recorded with the flag, logged as a warning and marked in `folder ls`. Nothing retries it by itself:
the later write-back changes the upper, and the next pass takes another snapshot.

## Steps

| # | Step | Go | C++ | Test |
|---|---|---|---|---|
| 1 | The overlay tree is mounted with `control=<store>/control.sock`; a git folder is not (control= turns the writeback cache and passthrough off) | done: `overlay_snapshot.go:controlOption`, `folder.go:folderMountOptionsWith` | done: `folder_fuse.cpp:folder_mount_options`; every caller mounts by `folder_lifecycle.cpp:folder_mount_request` | `TestControlSocketIsTheOverlayKinds` |
| 2 | Record: `snapshot` of the folder record, `dir` of its pending operation | done: `folder.go:folderRecord`, `folderPending` | done: `journal_folder.cpp` schema, reader, writer; `tests/formats/folder-record-overlay.golden` | C++: extend the record round trip with a Go-written overlay record |
| 3 | Snapshot job: remove unrecorded leftovers, `fuse-overlayfs --snapshot`, its JSON answer or its reason | done: `overlaySnapshotJob`, `askSnapshot`, `takeOverlaySnapshot` | done: `overlay_snapshot.cpp:overlay_snapshot_job`, `ask_snapshot`, `take_overlay_snapshot`, dispatched in `commands.cpp` | `TestOverlaySnapshotOfALiveWriterIsOneInstant`, `...FailuresCarryTheForksReason`, `...StateSettles`, `overlaydur_mapped_store_is_in` |
| 4 | Schedule: the folder pass (60 s, and its kicks) snapshots an upper that changed | done: `overlayTick`, `folder_shadow.go:folderTickOne` | done: `folder_tick.cpp:overlay_tick` | `overlaydur_tick_snapshots_once`, `overlaydur_change_takes_another` |
| 5 | Release, reap and `rm` delete the snapshot with the folder, under the `.remove` journal; no last snapshot is taken (R24) | done: `folder_shadow.go:removeFolder`, `overlay_snapshot.go:removeTree` | done: `folder_shadow.cpp:remove_folder`, `overlay_snapshot.cpp:remove_client_tree` | `overlaydur_release_deletes_all`, `overlaydur_remove_*` (4 kill points), `overlaydur_release_on_a_full_disk` |
| 6 | Reaper: no work in the upper -> stopped, looked at again, removed; work -> kept, not unmounted | done: `overlayWork`, `overlayReap` | done: `overlay_snapshot.cpp:overlay_work`, `reaper.cpp:overlay_reap` | `TestOverlayWorkIsReadFromTheUpper`, `overlaydur_reaper` |
| 7 | `folder ls`/`status` report `changes` (read from the upper at the request), `snapshot`, `snapshot_error`; `workspace rm` goes by `changes` | done: `overlayChangesOf`, `folder.go:folderView`, `printFolder`, `workspace_rm.go:workspaceFolderRetained` | done: `commands.cpp` (view and text), `client_main.cpp` (`rm`; cases `rm-changes-*` of `wscli-go.golden.json`) | `TestWorkspaceRmOfAnOverlayFolderGoesByItsChanges`, `overlaydur_ls_text`, `overlay_rm_guard_*`, `overlay_rm_discard_*` |
| 8 | Store loss: new lowers of the pinned version, the upper by `restore=`; a surviving upper stays; no snapshot -> lost | done: `overlayRestoreLost`, `overlayRestoreJob` | done: `overlay_snapshot.cpp:overlay_restore_lost`, `overlay_restore_job`, `overlay_finish_restore` | `overlaydur_restore_*` (whole and at the 3 kill points), `overlaydur_store_loss`, `overlaydur_no_snapshot_is_lost`, `overlaydur_killed_restore_job_then_lost` |
| 9 | Ledger: the snapshot is booked like a shadow, at the upper's cap; both copies must fit beside `min_free_bytes` before a new one is made, else the old one stays and the failure is recorded | done: `folder_shadow.go:runFolderPass`, `overlaySnapshotJob` | done: `space_loop.cpp:sync_folders`, `overlay_snapshot_job` | `overlaydur_ledger_books_the_snapshot`, `overlaydur_no_room_*`, `TestOverlaySnapshotNeedsRoomForBothCopies` |
| 10 | Go/C++ parity: Go's answers recorded on one fixture and compared byte for byte | the recorder's source | done: `cpp/tests/goldens/overlay_snapshot_go.golden` | ctest `OverlaySnapshot.Golden`: `tests/record_overlay_snapshot.py` (80 cases, and the two programs in turns on one folder: neither takes a snapshot of a state the other recorded) |

The `overlaydur_*` checks are `tests/folder_acceptance.py --only overlaydur`, the `overlay_rm_*` ones `tests/workspace_acceptance.py`
(real daemon, real units, two users, real containers).
`overlaydur` runs against either service: give it a `--tree` with the C++ `wscore_control` as `workspaced` and the Go
`workspace` (the C++ client's `up` is not ported, so the `overlay_rm_*` checks with real containers run on Go only; the C++
client's `rm` is compared with Go's recorded answers).

### Port defects this found, fixed with it

- The daemon died at an upper with a directory of mode 000: `std::filesystem::recursive_directory_iterator` throws from its
  increment, and the folder pass measures every upper (`dir_bytes`, `walk_stamp`; `walk_dir.cpp` is Go's WalkDir).
- A created folder's ledger booking was never freed: requests, start and the folder pass each counted booking ids of their
  own (`space_ledger.hpp:next_id`).
- `readonly_plugin_timeout_seconds` 0 means 10 s; three commands used it as 0 s and could not reach the snapshotter.
- A mount made `<store>/upper` when it was missing, so a lost store came back as an empty folder.
- `owner_uid`, `bytes`, `cap`, `clean` and `ignored_work` of the release's and shadows' audit lines were JSON strings.
- A release of an overlay folder did not stop its unit; the testhooks build had no JOB_GATE.

## Ruling R24

A snapshot lives exactly as long as its folder. A released folder pins no version; there is no expiry and no command
that restores one: `restore=` serves a store loss only. `down` keeps the folder and `up` reuses it. `folder release ID`
has no guard; `workspace rm` has.

Client changes wait during a snapshot (measured here: 46-129 ms for a 64 MiB upper without reflinks).

## Not covered

- A folder mounted before this change has no control socket: its snapshots fail until it is mounted again.
- The socket's path is limited to 107 bytes; a longer `root` makes the mount of overlay folders fail.
- A store loss in the first seconds of a folder, before its first snapshot, marks it lost even if nothing was written.
- The free-space check counts bytes, not inodes, and assumes no reflinks. A disk that fills during the copy fails the
  copy; the previous snapshot stays then too.
- `workspace rm` reads the upper, then releases: a change between the two is deleted. The container is down and the
  folder unleased by then.
- The release writes its journal and the record to `state`: it cannot be done when that disk is full.
