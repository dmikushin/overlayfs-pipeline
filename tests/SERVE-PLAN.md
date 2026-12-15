# `serve` port plan

## Reference and scope

This plan ports `serve` and its direct plugin-server callees from
`internal/engine/main.go` and `internal/engine/snapstore.go`. The Go reference
is authoritative. The server is a readiness gate for the locally implemented
snapshot store; it is **not** a containerd gRPC/protobuf Snapshotter service.

The wire protocol is plain UTF-8 line framing:

- Client sends exactly `STAT readiness\n`.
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
| `lockBoot` | `SnapshotStore::open_shared` contains shared side only | exclusive-to-shared boot transition missing |
| `openMeta` | `SnapshotStore::open_meta` | present |
| `backend.{Stat,Usage,Prepare,View,Commit,Remove,Walk,Cleanup}` | `SnapshotStore` methods | present |
| `pluginListen` | none | missing |
| `serve` | none | missing |
| `serveOn` | none | missing |
| `serveReadiness` / `answerReadiness` | none | missing |
| `acceptSilently` | none | deferred: Go test hook only |
| `fillReserve` / `startStoreMaintenance` | existing workspace service paths, not plugin listener | outside the first server slices; map before integration |

## Ordered, independently testable steps

1. **Plugin listener acquisition.** Add a `snapserve` core boundary that checks
   its pre-existing socket directory for directory type, mode private from group
   and other, and effective-UID ownership; opens `<socket>.lock` at 0600;
   takes nonblocking exclusive `flock`; replaces only a stale socket after the
   lock is held; binds and listens. Compare all refusal text and filesystem
   effects with a small Go probe invoking `pluginListen` through existing
   engine tests or an in-package Go fixture. C++ tests cover private owner/mode,
   held lock, stale replacement, and successful bind.
2. **Open sequence and boot-lock lifetime.** Add the exclusive boot lock,
   `open_meta`, cleanup, and downgrade to shared before readiness is served.
   C++ tests run two local processes/stores and prove a successor cannot open
   before predecessor close, while Go records the same ordering on the fixture.
   Reuse existing `check_metadata`, `open_meta`, `cleanup`, and `SnapshotStore`
   operations; do not add a second metadata implementation.
3. **Readiness accept loop.** Serve the exact line protocol on the listener;
   terminate cleanly when the supplied cancellation/stop source closes the
   listener; one worker per connection. Test `STAT readiness`, malformed line,
   a lost-metadata refusal before listen, and a non-notfound `Stat` error.
   Run Go's `probeSnapshotter` against both Go and C++ local servers on the
   same fixture, recording replies and exit status.
4. **`serve` composition.** Compose listener acquisition with the boot/open and
   readiness steps; ensure socket lock and listener descriptors are released in
   Go order. Compare stale-socket restart and lock-conflict results against Go.
5. **Daemon integration.** Identify the C++ start-attempt owner and connect the
   composed service without changing control-server behavior. Add a local
   startup/readiness/restart test. This step also maps `fillReserve` and
   `startStoreMaintenance` to already-porting service ownership before calling
   either; neither is guessed into the plugin listener.
6. **Go-only test hooks.** Only if an existing C++ testhook architecture needs
   equivalent coverage, port `PLUGIN_SILENT` and store-open delay as configured
   testhooks. Production code remains hook-free in release builds.

Each step runs
`cpp/run-tests.sh -R '<its tests>|Snap|Lock|Identity|StoreLoss'` in release and
testhooks configurations with `OVERLAYFS_PIPELINE_SCRATCH=/home/marcusmae/scratch/overlayfs-pipeline`.
