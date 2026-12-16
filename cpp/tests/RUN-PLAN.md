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
| `run` flag parsing and dispatch | ported | `commands::request_main` dispatches `run`; request flag parsing validates `-commit`, `-generation`, and repeated `-protect`. Host-only request scenarios still need Go recordings. |
| `checkName` | ported | Go probe records exact `managedName` matching (only `build|ckpt|arch|rest-` followed by 32 lowercase hex), `%q` and `clipClient`; project reserved prefixes such as `flat-` remain valid. |
| destination/parent depth resolution | ported | `resolve_build` validates absence, committed parent chain and checkpoint boundary before admission. |
| `-protect`, parent, destination leases | ported | `run` retains shared leases for every `-protect`, generation, and destination; active build lease owns cleanup. |
| admission | partly present | `count_admission`, pause refusal, archive-headroom space check, and `maintenance.request` touch are in the run composition; low-space waiting for `maintenance.ran`, maintenance interval suppression, space-account diagnostic, and Go log records remain. |
| active snapshot prepare/commit/abort | ported | active key is tracked before `prepare`, transient cleanup removes it on every error, then success restores workdirs and commits the destination. Host-only success/failure/kill scenarios remain. |
| checkpoint | ported, host-only success path pending | `checkpoint_snapshot` uses Go's checkpoint lease, shared maintenance lock, chain-usage space admission, transient view/root, fork mount, `cp -a`, and commit; it returns compaction facts so `run` emits Go's `compacted` record through the request logger. Go-equal existing-flat and short-space controls pass. |
| audit/log records | partly present | run emits preparing, prepared, command-failed, committed, and checkpoint-compacted records; exact Go audit comparison remains. |
| snapshot mount and command execution | ported, host-only | `run_mount_worker` receives the forked snapshot and active lease; host policy currently refuses its user namespace, so the success path requires the coordinator's namespace host. |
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

## Next: project-path build isolation (restore-runtime)

The operator path deliberately has no `OVERLAY_LAND_PROJECT`. The restore-runtime
slice must port the project branch of `Config.isolation`
(`internal/engine/isolation.go:93-164`), including claims, `minimal_root`, and
its project exposes. It must then port `forkFiles` and its post-pivot helper
mount (`internal/engine/forkmount.go:92-200`,
`internal/engine/main.go:978-1013`), followed by the private network. The build's second user/mount namespace
(`internal/engine/main.go:1030-1040`) belongs to the operator `run` path as
well: inherited cover mounts are locked there before the command executes.
