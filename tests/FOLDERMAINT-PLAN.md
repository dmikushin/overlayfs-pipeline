# Folder and agent maintenance port plan

Evidence references the Go reference checkout at `/home/marcusmae/forge/overlayfs-pipeline`, and C++ status is the task baseline `main` (`24ad3b3a`).  The Go test/reference observations must determine C++ expectations; no `internal/` file will be changed.

`git show swarm/RUNTIMEREC:tests/RUNTIMEREC-PLAN.md` failed because that path is absent from the supplied branch.  The coordinator ruled that `recheckAfterUp` belongs to `swarm/RUNTIMEREC`; this slice will not port it.

| Go activity | Go location and behavior | C++ baseline grep result | planned status |
|---|---|---|---|
| Periodic folder pass | `internal/engine/daemon.go:846-847` starts it; `internal/engine/folder_shadow.go:840-868` runs `folder -op tick` then ledger `syncFolders`; `:871-896` executes immediately and every `folderTickPeriod`; `:49-51` sets the interval to 60 seconds. | `cpp/core/folder_pass.{hpp,cpp}` now starts the daemon-owned runner, performs the immediate pass, and coalesces later kicks. `tests/record_folder_pass.py` records Go and C++ `execve` under `strace -f`; `cpp/tests/goldens/folder_pass_go.golden` is the normalized Go oracle. | Done in `89340d8b`: Go-equal start argv, scrubbed env keys and failure log; fixed 60-second interval has no config knob, so deterministic C++ test proves interval wait and kick coalescing. Host-only: tick paths that call `start_folder_mount` require FUSE/systemd. |
| Post-reply folder kick | `internal/engine/daemon.go:1384-1387`: successful non-`ls` folder request calls `kickFolderPass()` after reply/audit flush. | `cpp/core/control_server.cpp:1197-1201` kicks `FolderPass` only after exit 0, `folder`, `-op`, and non-`ls`. | Done in `ee7f075d`; `FolderPass.StartsWithTheGoTickArgvAndCoalescesKicks` proves one resulting pass for excess kicks. |
| `recheckAfterUp` | `internal/engine/daemon.go:1365-1371`: successful `up` calls `recheckAfterUp` before log/reply; implementation is `internal/engine/storeloss.go:688-`. | No C++ grep hit for `recheckAfterUp`; startup/recovery remains separately partial. | Owned by `swarm/RUNTIMEREC` by coordinator ruling; do not port in this slice. |
| Agent listener, proxy and sync | `internal/engine/daemon.go:508-509` creates/closes channels; `:853` synchronizes after recovery; `:855-865` synchronizes every reap interval; `:1388-1390` synchronizes after successful folder create/release. `internal/engine/folder_agent.go:75-1153` includes listener, peer auth, wire framing, proxy translation through `runRequest`, client-pack delivery and shadow/rechain effects. | `cpp/core/agent_client.cpp` provides client only; `cpp/core/control_server.cpp` has no listener, proxy translation, pack delivery or channel sync. | Moved by coordinator ruling to `AGENTSRV` after `DISPATCH` and `STAGEPASS` land. No listener-only refusal server: Go has no such mechanism. Host-only names remain exactly `setfacl` listener ACL and FUSE/systemd-created parent directories. |

## Commit sequence

1. This plan.
2. Done: port and prove periodic folder pass plus post-reply folder kick, with a Go daemon recording on the same fixture (`ee7f075d`, `89340d8b`).
3. Moved: `AGENTSRV` owns the complete Go `folder_agent.go` listener/proxy/delivery/sync after `DISPATCH` and `STAGEPASS` land.
4. Done for this slice: `cpp/run-tests.sh -R 'Folder|Agent|Reaper|ControlServer|Tick'` passed in release and testhooks (109/109 each). The recorder stopped each daemon by the PID it started; no mount was created by this recorder.
