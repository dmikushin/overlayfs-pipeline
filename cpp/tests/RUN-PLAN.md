# `run -commit` port plan

## Reference

Go dispatches `run` in `internal/engine/main.go:516-527`: it requires a command
and `-commit`, validates `commit`, `generation`, and every `protect` name with
`checkName`, then calls `runBuild`. `runBuild` is in
`internal/engine/publication.go:160-303`.

The expected command path is:

1. validate command, snapshot names, and destination absence;
2. retain shared leases for `-protect`, `-generation`, and destination;
3. admit the build and take the shared maintenance lock;
4. resolve a physical parent, checkpoint if the chain is too deep, and prepare
   `build-<id>`;
5. mount the prepared snapshot and execute the command in its namespace;
6. restore work directories, abort the active snapshot on every failed path, or
   commit it to `-commit` after success.

## Inventory at `swarm/RESTORERT` base `6d9b3117`

| Go responsibility | C++ status | Location / next step |
| --- | --- | --- |
| `run` flag parsing and dispatch | missing | `commands::request_main` has no `run`; add after independent helpers have a public interface. |
| `checkName` | ported | Go probe records exact `managedName` matching (only `build|ckpt|arch|rest-` followed by 32 lowercase hex), `%q` and `clipClient`; project reserved prefixes such as `flat-` remain valid. |
| destination/parent depth resolution | missing | `SnapshotStore::{stat,prepare,commit,remove}` exist; implement `resolve_build` without mounting. |
| `-protect`, parent, destination leases | partly present | `project_flock` and lease machinery exist in `project.cpp`; the run-specific ownership/cleanup protocol is missing. |
| admission | partly present | `count_admission`, pause refusal, archive-headroom space check, and `maintenance.request` touch are in the run composition; low-space waiting for `maintenance.ran`, maintenance interval suppression, space-account diagnostic, and Go log records remain. |
| active snapshot prepare/commit/abort | primitives present | `SnapshotStore::{prepare,commit,remove}` exist; compose only after execution becomes available. |
| checkpoint | API declared, implementation absent | `checkpoint_snapshot` must materialize the merged parent into `flat-<parent>` under Go's mount/execute lifecycle. |
| audit/log records | primitives present | audit and request logging exist; exact `runBuild` records require the run execution path. |
| snapshot mount and command execution | unavailable on main | `swarm/ARCH` owns `cpp/core/mount_worker.{hpp,cpp}` (not landed). Its public interface is `run_mount_worker(target, snapshot, argv)`. |
| `build-exec-gate` | independently port-able | Go `main.go:1077-1096`: fd 3 byte gate then exec. Its meaningful success path is exercised by ARCH's mount worker; unit refusal/argument cases can be ported now. |

## Ordered testable steps

1. `check_name` and `resolve_build`: Go-probe tables cover managed names,
   clipping, duplicate destination, missing/non-committed parent, invalid flat
   checkpoint, and checkpoint-depth boundary. These do not need a namespace.
2. `build-exec-gate`: Go `workspaced` recordings cover usage, closed gate,
   PATH lookup, permission, exec-format refusal, and the fd-3 exec handoff.
   Its namespace-producing caller remains deferred until `swarm/ARCH` lands.
3. After `swarm/ARCH` lands, compose preparation, worker execution, abort and
   commit as `runBuild`; then expose `run` dispatch and test the source seed
   request path.

No direct filesystem checkout substitutes for Go's `run -commit`: Go materializes
inside the snapshot mount and its namespace, so doing that on the host would add
a mechanism the reference does not have.
