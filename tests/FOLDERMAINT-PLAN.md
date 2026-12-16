# Folder and agent maintenance port plan

Evidence references the Go reference checkout at `/home/marcusmae/forge/overlayfs-pipeline`, and C++ status is the task baseline `main` (`24ad3b3a`).  The Go test/reference observations must determine C++ expectations; no `internal/` file will be changed.

`git show swarm/RUNTIMEREC:tests/RUNTIMEREC-PLAN.md` failed because that path is absent from the supplied branch.  Therefore it does not establish that `recheckAfterUp` belongs to the other slice.  The action is nevertheless recorded separately below so its ownership can be resolved from the actual branch contents before implementation.

| Go activity | Go location and behavior | C++ baseline grep result | planned status |
|---|---|---|---|
| Periodic folder pass | `internal/engine/daemon.go:846-847` starts it; `internal/engine/folder_shadow.go:840-868` runs `folder -op tick` then ledger `syncFolders`; `:871-896` executes immediately and every `folderTickPeriod`; `:49-51` sets the interval to 60 seconds. | `cpp/core/folder_tick.{hpp,cpp}` has only `folder_tick`; `cpp/core/control_server.cpp` has no `startFolderPass`, `folder_tick`, or folder-pass lifecycle wiring. | Port daemon-owned runner and bounded coalescing kick, reusing `folder_tick`, folder-shadow/gitstate and folder-job primitives. Host-only: tick paths that call `start_folder_mount` require FUSE/systemd. |
| Post-reply folder kick | `internal/engine/daemon.go:1384-1387`: successful non-`ls` folder request calls `kickFolderPass()` after reply/audit flush. | `cpp/core/control_server.cpp:1192-1194` triggers only `reaper`; no folder condition/kick. | Port after test records Go ordering and qualifying request operations. |
| `recheckAfterUp` | `internal/engine/daemon.go:1365-1371`: successful `up` calls `recheckAfterUp` before log/reply; implementation is `internal/engine/storeloss.go:688-`. | No C++ grep hit for `recheckAfterUp`; startup/recovery remains separately partial. | Do not port until owner resolves absent `swarm/RUNTIMEREC:tests/RUNTIMEREC-PLAN.md`; this is runtime recovery behavior, not folder/agent maintenance. |
| Agent listener and sync | `internal/engine/daemon.go:508-509` creates/closes channels; `:853` synchronizes after recovery; `:855-865` synchronizes every reap interval; `:1388-1390` synchronizes after successful folder create/release. `internal/engine/folder_agent.go:75-179` supplies sync/listen/serve. | `cpp/core/agent_client.cpp` provides client only; `cpp/core/control_server.cpp` has no agent channel/sync; test `cpp/tests/agent_channel_test.cpp` compares client path only. | Port listener, proxy and synchronization using existing agent-client wire pieces, with Go-recorded fixture. Host-only: `setfacl` listener ACL and FUSE/systemd-created parent directories. |

## Commit sequence

1. This plan.
2. Port and prove periodic folder pass plus post-reply folder kick, with a Go daemon recording on the same fixture.
3. Port and prove agent listener/sync, with a Go daemon recording on the same fixture.
4. Run `cpp/run-tests.sh -R 'Folder|Agent|Reaper|ControlServer|Tick'` in both test configurations after every implementation step.  Stop each daemon by its recorded PID and unmount only mounts created by these tests.
