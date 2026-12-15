# `serve` port plan

## Reference and scope

This plan ports `serve` and its direct plugin-server callees from
`internal/engine/main.go` and `internal/engine/snapstore.go`. The Go reference
is authoritative. The server is a readiness gate for the locally implemented
snapshot store; it is **not** a containerd gRPC/protobuf Snapshotter service.

The wire protocol is plain UTF-8 line framing:

- Client sends exactly `stat\n`.
- Once the store is open and the boot lock is shared, server calls
  `Snapshotter.Stat("readiness")`.
- `notfound` is success and replies `notfound\n`; a successful Stat also
  replies `notfound\n`; another error replies `err\n`.
- Malformed input or a read failure gets no reply and the connection closes.

`probeSnapshotter` in `internal/engine/snapstore.go` is the existing Go client
and directly verifies this protocol. No Go client for a containerd snapshots
API exists because this daemon does not implement that API. C++ tests can use
this recorded Go client/server protocol through a local UNIX socket fixture;
they must not connect to `/run`.

## Function map

| Go function | C++ counterpart on `main` | status |
| --- | --- | --- |
| `checkMetadata` | `ws::check_metadata` in `cpp/core/snapstore.*` | present |
| `lostMetadata` | `ws::check_metadata` | present |
| `lockBoot` | `SnapshotStore::open_plugin` | done: exclusive-to-shared transition |
| `openMeta` | `SnapshotStore::open_meta` | present |
| `backend.{Stat,Usage,Prepare,View,Commit,Remove,Walk,Cleanup}` | `SnapshotStore` methods | present |
| `pluginListen` | `ws::plugin_listen` | done |
| `serve` | `wscore_control serve` -> `ws::serve_plugin` | done |
| `serveOn` | `ws::serve_plugin` | done: plugin lock, boot/open, readiness |
| `serveReadiness` / `answerReadiness` | `ws::serve_readiness` | done |
| `acceptSilently` | `ws::serve_plugin` testhooks path | done: retains accepted FDs until stop |
| `fillReserve` / `startStoreMaintenance` | `AuditSession::open` fills `state/.reserve`; maintenance has no C++ plugin-store runner yet | reserve done; maintenance remains open |

## Ordered, independently testable steps

1. **Plugin listener acquisition. Done in `66bb65f`.** Added a `snapserve` core boundary that checks
   its pre-existing socket directory for directory type, mode private from group
   and other, and effective-UID ownership; opens `<socket>.lock` at 0600;
   takes nonblocking exclusive `flock`; replaces only a stale socket after the
   lock is held; binds and listens. Compare all refusal text and filesystem
   effects with a small Go probe invoking `pluginListen` through existing
   engine tests or an in-package Go fixture. C++ tests cover private owner/mode,
   held lock, stale replacement, and successful bind.
2. **Open sequence and boot-lock lifetime. Done in `95c0f7c`.** The C++ store
   holds exclusive `boot.lock` through open/recovery and cleanup, then downgrades
   shared until close. The test proves a contender is blocked until close;
   `GO111MODULE=on go test ./internal/engine -run TestOpenMetaRefusesVersion1DocumentThatNamesNothing -count=1`
   passed all 5 Go cases.
3. **Readiness accept loop. Done in `bb0631f`, corrected by `cbaaf0b`.** The
   C++ loop serves `stat\n`, one client worker per accepted connection, and
   closes malformed requests. A live Go `workspaced serve` fixture established
   the exact replies: `stat\n` -> `notfound\n`; `STAT readiness\n` -> EOF.
4. **`serve` composition. Done in `be6ce45`.** Listener, boot/open sequence,
   and readiness loop share descriptor lifetime; close removes the socket but
   retains `<socket>.lock`, as Go does.
5. **Daemon integration. Done in `abd545e`.** `wscore_control serve -config`
   loads the service config and runs the composed plugin server. The same local
   client observed the Go and C++ replies above; each process was stopped by
   its own recorded PID.
6. **Go-only test hooks. Done.** The testhooks build alone reads Go's
   `BUILD_SNAPSHOTTER_TEST_PLUGIN_SILENT` and config-sibling
   `test-hooks/STORE_OPEN_DELAY_SECONDS`; release hook implementations do not
   read them. `PLUGIN_SILENT` retains accepted client FDs without replying until
   stop; the delay occurs after listener acquisition and before store open.

Each step runs
`cpp/run-tests.sh -R '<its tests>|Snap|Lock|Identity|StoreLoss'` in release and
testhooks configurations with `OVERLAYFS_PIPELINE_SCRATCH=/home/marcusmae/scratch/overlayfs-pipeline`.
