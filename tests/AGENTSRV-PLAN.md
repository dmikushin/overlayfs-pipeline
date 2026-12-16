# Agent channel server port plan

## Scope and oracle

This plan ports the daemon half of the per-folder agent channel from
`internal/engine/folder_agent.go` (lines 55-1283) and its daemon hooks in
`internal/engine/daemon.go`. The Go source is authoritative. Expected values
come only from a Go `workspaced` daemon and the Go `workspace` client binary
(`cmd/workspace`); the C++ daemon is compared against them on the same
fixture.

The C++ client (`cpp/core/agent_client.cpp`) and the workspace front-end
`agent` dispatch were ported before this slice. They are listed here as the
baseline that the new server must satisfy, and their existing Go-recorded
test (`AgentChannel.GoComparedHarnessRecordsEveryRequiredErrorPath`) stays
the regression proof.

Every port item below states the Go piece by `file:line`, the C++ status at
`main` `218ad083`, and the Go-recorded test that proves it. A test that runs
the C++ daemon against the Go daemon and the Go client is named
`AgentServer.GoAndCppStatusOverAgentChannel` (item 1) and its later
companions in `cpp/tests/agent_server_test.cpp`; host-only cases are named in
each item and must not be emulated or skipped silently.

## Ported baseline (not a port item)

| Go piece | C++ status | Go-recorded proof |
| --- | --- | --- |
| `agentClient` (`folder_agent.go:691-744`), `clientHeadFile` (`:748`), `agentEnv` (`:851`), `clientDelivery` (`:759-806`), `stagedBlobs` (`:815-849`), `emptyClientPack` (`:1159-1176`); `controlReply.folder_head` parse (`daemon.go:220-223`) | Ported: `cpp/core/agent_client.cpp:39-441`, `cpp/core/control_client.cpp:131-190`, `cpp/client_main.cpp` agent route | `AgentChannel.GoComparedHarnessRecordsEveryRequiredErrorPath` (`tests/agent_channel/run.sh`: `TestAgentChannelTranscript`, `TestAgentChannelExt`), including `sync-outside-repo-tmpfile-refusal`, pack SHA/objects, head-file cases |
| `folder_paths` validation (`folder_agent.go:450-467`) | Ported: `cpp/core/control_protocol.cpp:677-699` (`folder_paths`, used by `check_request` and folder undelete dispatch) | `FolderOpsGo.RefusalsMatchRecordedGo`; extension harness `AgentChannelExt` (`reply-head-*`) |
| overlay kind gate `AgentGit()` (`folder_agent.go:340-342`, `folder_kind.go`) | Ported helper: `cpp/core/overlay_folder.cpp:129-146` (`overlay_agent_git_request`) | `overlay_folder_test.cpp` cases mirroring Go `TestAgentGitRequestsOfAnOverlayFolderAreRefusedByKind` |

## Port items

### Item 1. Listener and the `status` request (first port)

Go pieces:

- Channel registry and lifecycle: `agentChannelsPtr` (`folder_agent.go:58`),
  `agentChannels`/`newAgentChannels` (`:60-71`), `agentSocketPath` (`:73`),
  `sync` (`:80-121`), `closeAll` (`:123-133`). Daemon hooks:
  `daemon.go:508-509` (create at start, close all at shutdown),
  `daemon.go:853` (first sync in `startMaintenance`).
- Listener: `listenAgent` (`folder_agent.go:138-160`): parent stat, stale
  socket removal, `net.ListenUnix`, `SetUnlinkOnClose(false)`, mode `0600`,
  `setfacl -m u:<owner>:rw`.
- Accept loop: `serve` (`:162-179`).
- Refusal format: `agentRefusal` (`:182-184`).
- Per-connection handler: `handle` (`:186-285`): `SO_PEERCRED`
  (`peerCred`, `daemon.go:871`), `loadFolder`, owner-uid check,
  `adm.connect`, read/request deadlines, `readRequest` framing
  (`daemon.go:971-1038`), descriptor count (`wantFiles` 3, or 4 when
  `agentNeedsPack` `:315-317`), translate, `checkRequest`, request-id record,
  `agent request forwarded` log, `runRequest` hand-off.
- Reply: `reply` closure (`folder_agent.go:194-205`), `controlReply`
  JSON with `request` and `folder_head`, write deadline, `agent request
  refused` log; `folderHead` (`:1102-1109`), `folderHeadFile` (`:904`);
  `marshal_reply` missing `folder_head` in `cpp/core/control_protocol.cpp:766`.
- Translation for `status`: op allow-list `agentChannelOps` (`:56`),
  common gate `agentTranslate` (`:327-359`, tips limit `:320`),
  `agentTranslateNoPack` status branch (`:427-434`).
- Request-id ledger: `agentRequestsPath`/`recordAgentRequest`
  (`:287-301`); `folder.go` `forgetFolder` removes `<id>.requests`.
- Status command body: `folderStatus` (`:471-486`), `folderTrashEntry`
  (`:488-492`), `trashEntries` (`:495-525`), `stampAfter` (`:528-539`),
  `folderAllowed` (`folder.go:473-478`), and the `folder -op status`
  dispatch (`folder.go:422-424`, `:461-462`).

C++ status at `main`: NOT-PORTED. Control-server helpers exist and are
reused: `peer_cred`, `read_request`, `spawn_request`, `await_supervisor`,
`Admission`, `RequestLog`, `write_reply` (`cpp/core/control_server.cpp`);
`folder_view_json`/`folder_list_cmd` (`cpp/core/commands.cpp:3781-3915`);
`trash_entries` is PARTIAL (`cpp/core/folder_overlay.cpp:441-492`: no byte
sizes, directory-entry order not lexical). `folder -op status` returns
`folder status not implemented` (`cpp/core/commands.cpp:5835`).

Go-recorded test: `AgentServer.GoAndCppStatusOverAgentChannel` — the Go
daemon and the C++ daemon on the same fixture; the Go `workspace` client
(`agent status`, plus status refusals) against each; compare stdout, stderr,
exit, `audit.jsonl`, `audit-argv.jsonl` and `state/folders/<id>.requests`.
Cases: owner status (stdout JSON incl. trash, banner exit 0), foreign-owner
peer-uid refusal (exit 2, no child, refusal audit), `status extra` argument
refusal, unknown op refusal. Host-only cases (named, not part of the
ordinary fixture): real ACL connect as the folder owner when the owner uid
differs from the daemon uid; real systemd user-manager unit state (tests
substitute a fake `systemd-run` script); setfacl absent/ACL-less filesystem;
periodic sync and channel reopen (item 7).

### Item 2. `ls` request

Go pieces: `agentTranslateNoPack` ls branch (`folder_agent.go:435-439`),
`agentChannelOps` ls, `handle` forwarding (`:275-284`), `runRequest` post
branch `folder -op ls` not kicking the folder pass (`daemon.go:1388-1392`).

C++ status: NOT-PORTED on the channel; `folder_list_cmd` itself is ported
(`cpp/core/commands.cpp:3879-3915`).

Go-recorded test: `AgentServer` differential `workspace agent ls` and
`workspace agent ls -json` (filtered to the channel's folder by `-id`),
comparing stdout/stderr/exit/audit/requests; Go `TestFolderListOnlyId` is
the recorded behaviour for the `-id` filter.

### Item 3. `undelete` request

Go pieces: `agentTranslateNoPack` undelete branch (`:440-445`), `folderPaths`
(`:450-467`), `folderUndeleteCommand` (`:545-580`), `folderUndelete`
(`:585-646`), `shown` (`:650-666`), `isWhiteout` (`:668-674`),
`removeWhiteoutNoFollow` (`:676-683`).

C++ status: NOT-PORTED in the folder request child. `folder_paths` is
ported (`cpp/core/control_protocol.cpp:677-699`); `folder_undelete` core is
ported (`cpp/core/folder_overlay.cpp:853`) but the child dispatch returns
`folder undelete not implemented` (`cpp/core/commands.cpp:5665-5681`).

Go-recorded test: channel refusal cases through the Go client and both
daemons (path validation, missing folder, foreign owner) comparing
stderr/exit/audit; host-only success case with a real FUSE mount and
systemd job unit.

### Item 4. `explain` and `sync` translation and request git views

Go pieces: pack branch of `agentTranslate` (`:360-424`): `sweepRequestViews`
(`:1223-1239`), request view naming and `buildFolderGitViewAt`, missing-pack
refusal, `deliverClientPack` call, `deliveredToWaiting`, `inRepo`,
`sync`/`explain` branches, `agentRequestKnown` (`:303-306`), `maxAgentTips`
(`:320`), `checkRequest` of translated argv.

C++ status: PARTIAL. `build_folder_git_view_at` is ported
(`cpp/core/folder_repo.cpp`); `sweep_request_views` is partial and wrong for
live views (`cpp/core/folder_lifecycle.cpp:452-472` removes every matching
dir without the pid-liveness check of Go `:1231`); `agentRequestKnown` and
the translate itself are NOT-PORTED.

Go-recorded test: `TestAgentRequestIgnoresCommondirRace`,
`TestAgentRequestImportsClientPack`, `TestSweepRequestViewsAfterKilledRequest`;
new `AgentServer` cases for `agent explain` (unknown key, request id from
`.requests` vs foreign request id) and `agent sync` refusals; host-only full
import is item 5.

### Item 5. `deliverClientPack`, shadow cap, folder head and its primitives

Go pieces: `deliverClientPack` (`:919-1063`), `shadowCapError` and its log
record (`:887-900`, `:959-967`, `:1025-1027`), `emptyPackFile`
(`:1067-1078`), `shadowMissingObjects` (`:1181-1217`), `heldCommits`
(`:1081-1098`), `folderHead` reply value population (`:1102-1109`),
`folderHeadFile` (`:904`).

C++ status: PARTIAL. `ensure_shadow_repo`, `folder_head_bytes`,
`write_folder_head`, `copy_objects` live in `cpp/core/folder_repo.cpp`;
`lock_objects` (`folder_repo.cpp:1324`) is `lockShadowObjects`. The import
itself, empty-pack header check, missing-object query, held-commits query
and `folderHead` are NOT-PORTED. `control_protocol.cpp` `marshal_reply`
dropped `folder_head`.

Go-recorded test: `TestAgentRequestImportsClientPack`,
`TestEmptyClientPackImports`, `TestEmptyClientPackLeavesNoName`,
`TestTruncatedClientHeadIsDropped`; new `AgentServer` differential
`workspace agent sync` (incremental pack, folder_head in reply, head file
written by the client) and a shadow-cap refusal case from Go.

### Item 6. Delivery bookkeeping and leftovers

Go pieces: `lockShadowObjects` (`:865-882`), `dropDeliveryKeeps`
(`:1113-1128`), `deliveredMarker`/`deliveryKeep` constants (`:855-858`),
`deliveredToWaiting` (`:1135-1153`), `sweepDeliveryLeftovers`
(`:1246-1283`).

C++ status: PARTIAL. `lock_objects` and `drop_keeps`
(`cpp/core/folder_shadow.cpp:1118`) are ported; the `.requests` cleanup is
in `cpp/core/folder_lifecycle.cpp:1096`; the `delivered` marker is noted by
`cpp/core/reaper.cpp:243`. `deliveredToWaiting` and
`sweepDeliveryLeftovers` are NOT-PORTED as the agent-path steps.

Go-recorded test: `TestDropDeliveryKeepsRerun`,
`TestSweepDeliveryLeftovers`, `TestSweepSparesGitTemporaries`; new
`AgentServer` sync differential that leaves and sweeps leftovers; host-only
deferred rechain inside a request (`tests/folder_acceptance.py`).

### Item 7. Channel lifecycle triggers and shutdown

Go pieces: daemon hooks `daemon.go:863` (sync every reap interval),
`daemon.go:1390` (sync after successful `folder create`/`release`),
`agentChannels.sync` reopen when the socket file disappeared (`:98-104`),
close when a folder is gone (`:114-120`), `closeAll` on daemon return
(`daemon.go:509`), accept failure warning (`folder_agent.go:166-174`).

C++ status: NOT-PORTED (only the start-time sync belongs to item 1; the
periodic ticker, post-request sync and socket-missing reopen are absent).

Go-recorded test: host-only cases presented as named scenarios: `reap-tick`
sync opens a folder created after daemon start, `create/release` request
sync opens/closes the channel, socket removed while open reopens at the next
sync, channel closed when the record disappears. `TestAgentChannelSyncSkipsAFolderWithoutARepository`
and `TestListenAgentRerunAfterKill` are the Go-recorded unit proofs.

Honest scope note: `folder -op create` is not ported in this tree
(`cpp/core/commands.cpp` still answers `folder create not implemented` at the
create op's two refusal branches, ~5779 and ~5790), so the create half of the
create/release hook at `cpp/core/control_server.cpp:1510` is only wired, not
exercised or compared against Go. The Go-recorded lifecycle test compares the
release half only (`folder -op release frel`). Commit `1c60b8a5`'s subject
says "create/release sync" even though only the release half was compared;
that overstates what was verified.

## Verification

Each port item runs
`cpp/run-tests.sh -R 'Agent|AgentChannel|ControlServer|Serve|Daemon'` in
release and testhooks configurations with
`OVERLAYFS_PIPELINE_SCRATCH=/home/marcusmae/scratch/overlayfs-pipeline` and
no `TMPDIR`, then commits. Tests stop every daemon they start by its recorded
PID and never connect to `/run` or touch `/home/marcusmae/scratch/t`.

Port items: 7.
