# Runtime recovery port plan

Baseline: `main` at `24ad3b3a` (grep performed 2026-12-16). This plan
covers the runtime-recovery rows only. Expected behaviour comes from the Go
implementation named below; no substitute mechanism is permitted.

## Go functions and C++ baseline

| Go function / call site | C++ status on main, found by grep | Planned action and evidence |
|---|---|---|
| `checkRuntimes`, `internal/engine/storeloss.go:644-686`; calls from `internal/engine/daemon.go:754-758,830-841` | PARTIAL: `cpp/core/commands.cpp:5035-5192`, wired by `cpp/core/commands.cpp:5235-5255`. It checks leases, adoption, fsync, project state, missing runtime, persisted restore records and display state, but stops at the restore-runner boundary at lines 5178-5180. | Retain the existing Go-ordered loop; make its restart branch run the Go-equivalent supervisor. Existing direct fixture: `CheckRuntimes.ProjectLoopShowsPresentAndMissingRuntimeAsGo`, `cpp/tests/daemon_recovery_test.cpp:726-789`. |
| `startRestore`, `internal/engine/storeloss.go:716-770` | PARTIAL: in-memory `RestoreSeries`, `start_restore_series` at `cpp/core/commands.cpp:4970-5031`, invoked at 5158-5180. It has no cancellation context, takeover state, worker, backoff result or folder-pass kick. | Port series ownership, per-project worker and its success/failure/backoff transitions before adding takeover. Record Go for deterministic state/error cases; host-only: actual seed/runtime restoration requiring mounts or systemd units. |
| `superviseRestore`, `internal/engine/storeloss.go:786-818` | WAITING FOR `swarm/RUN`: no `supervise_restore`/`superviseRestore` grep hit in `cpp/core`; current `checkRuntimes` explicitly stops before it at `cpp/core/commands.cpp:5178-5180`. Its Go child is `self run -commit`, whose C++ `runBuild`/snapshot namespace executor is not landed. | After `swarm/RUN` lands, reuse its `run -commit` path plus landed `request-supervisor`, preserving Go parent-death, session, timeout, output-tail and busy-line behaviour. |
| `restoreRuntime`, `internal/engine/storeloss.go:827-841` | WAITING FOR `swarm/RUN`: `restore-runtime` occurs only in usage text at `cpp/core/commands.cpp:1990`; its required `restoreProject` source seed invokes Go `run -commit`. | After `swarm/RUN` lands, add Go argv validation, invoke direct restore project, and emit the exact busy/failure stdout terminal line and exit code. |
| `restoreProject`, `internal/engine/storeloss.go:847-` | WAITING FOR `swarm/RUN`: `swarm/RESTORERT` at `c255d860` landed folder restore/publication only. The only git seed callback is `ProjectConfig::seed` at `cpp/core/project.hpp:79-95`; Go `prepareSourceSnapshotCommand` invokes `self run -commit` in a snapshot namespace (`internal/engine/project.go:620-665`), while C++ has no `runBuild` executor. | Wait for the missing git source-seed primitive from `swarm/RUN`; do not substitute a host checkout. Then prove fixture result equals a Go recording. |
| `gateReason`, `internal/engine/storeloss.go:604-621` | NOT-PORTED: no `gate_reason`, `gateReason`, `runtime_gate` or `RuntimeGate` implementation grep hit in `cpp/core`; `cpp/core/runtime_state.hpp:3-9` explicitly says display only, never a gate. | Add the in-memory runtime gate at request admission with Go's restoring and restoring-failed text, and prove it against Go recordings. |
| `takeOverRestore`, `internal/engine/storeloss.go:583-596` | NOT-PORTED: no takeover implementation grep hit in `cpp/core`; `cpp/core/control_server.cpp:1048-1075` runs only `request::precheck_up`. | Before spawning a valid `up`, mark only its project taken over, cancel and join a running restore, then allow that `up` to take the project lock. Add a Go-recorded concurrency test. |
| `releaseTakeOver`, `internal/engine/storeloss.go:598-602` | NOT-PORTED: no release/takeover implementation grep hit in `cpp/core`. | RAII-release the per-project takeover after the request handling scope, matching Go's deferred release even on child failure. Exercise success and failure in the same Go-recorded fixture. |
| `strictMountOwners`, `internal/engine/daemon.go:1629-1654`; call at `daemon.go:1231-1248` | PARTIAL: `request::precheck_up`, `cpp/core/request_updown.hpp:51-60`, called at `cpp/core/control_server.cpp:1048-1075`, bounds and replaces the stream but does not parse declared mounts or check their ancestor ownership. | Port Go's daemon-side project parse and ownership walk while retaining the child's parse-error responsibility and descriptor replacement. Host-only: mount/ownership fixture whose expected result requires real mount topology. |
| ledger admission of `up`, `internal/engine/daemon.go:1250-1266` | PARTIAL: generic client admission at `cpp/core/control_server.cpp:1085-1099`; no Go `admissionKind`/space-job ledger admission is in this up path. | Port Go's `admissionKind` and space-ledger lifetime ordering for up. Test exact Go refusal/admission recording without test-only hooks. |
| `recheckAfterUp`, `internal/engine/storeloss.go:688-714`; call at `internal/engine/daemon.go:1365-1371` | NOT-PORTED: after request exit, `cpp/core/control_server.cpp:1183-1194` logs, replies, flushes and triggers reaper only. | Before reply for successful up, remove completed failed restore state if the runtime is now complete, persist removal, and show `up` with Go's detail. Prove with Go recording. |

## Parking prerequisites (recorded 2026-12-16)

This slice is parked until both `swarm/RUN` and `swarm/DISPATCH` land. The
following prerequisites were established from the current branch and must be
rechecked against the landed trees before implementation; they are not inferred
expected results.

1. `swarm/RUN` must provide the `run -commit` source-seed path used by Go's
   `restoreProject`. Until then, C++ cannot implement the real
   `restore-runtime` body without inventing a host-checkout substitute that Go
   does not have.
2. `swarm/DISPATCH` must make `restore-runtime` an actual direct command
   dispatch. At this baseline it appears only in `cpp/core/commands.cpp` usage
   text (line 1990); `cpp/control_main.cpp` has no branch for it.
3. C++ request completion must gain the three Go `runRequest` hook points:
   gated `generation` and `folder -op create` before the child starts;
   `takeOverRestore`/deferred `releaseTakeOver` after a successfully parsed
   `up` descriptor; and `recheckAfterUp` before the successful `up` reply.
   The current `cpp/core/control_server.cpp` owns the corresponding C++ request
   lifecycle but has no runtime-recovery state interface.
4. `commands::EngineConfig` must carry `restore_timeout_seconds`, which Go's
   `superviseRestore` consumes. `ControlConfig` parses that field, but
   `EngineConfig` and `engine_config()` omit it at this baseline.
5. `run_check_runtimes` deliberately stops after persistence and the restoring
   display state at `cpp/core/commands.cpp:5178`; its comment says no worker is
   launched. The port must replace this boundary with the real supervisor,
   rather than start a substitute process.
6. Before implementation, record Go runs for gate refusals, exact child argv,
   scrubbed environment and supervisor outcome, running/cancel/done/failed
   transitions, persisted failure/backoff state, audit/daemon log records, and
   successful-up recheck removal. The existing C++ tests only record the state
   immediately before this unported worker boundary; source reading is not an
   oracle for these values.

## Commit order

1. Implement `restore-runtime` dispatch and its direct Go-equal results.
2. Implement `superviseRestore` plus `startRestore` worker transitions, cancellation and backoff.
3. Implement runtime gate and `recheckAfterUp` at request completion.
4. Implement `strictMountOwners`, takeover/release and the up ledger admission in Go's request order.
5. Run `cpp/run-tests.sh -R 'Runtime|Restore|RequestUpDown|DaemonRecovery|StoreLoss|Up'` in release and testhooks configurations after each applicable commit, with `OVERLAYFS_PIPELINE_SCRATCH=/home/marcusmae/scratch/overlayfs-pipeline` and no `TMPDIR` override.

Host-only cases will be named exactly when their Go fixture establishes a required systemd unit or mount; none has been invented in this plan.
