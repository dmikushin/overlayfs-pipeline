# FSREAD handoff: ordinary command paths

The fs-read probe intentionally excludes the `normal` fixture. It contains no
running `serve` endpoint, so these differences are owned by the ordinary command
ports, not by config or state-format reading.

The commands below were measured on 2026-12-15 with the same fixture from
`/home/marcusmae/scratch/review-fsread/probe.sh`. Volatile `time`, `request`,
`invocation`, and `pid` fields are omitted from the text.

## Missing plugin socket

`status -config <fixture>/config.json` exits 1 in Go. `status` in
`internal/engine/status.go` calls its snapshot walk, whose missing endpoint
failure is recorded by the main dispatcher in `internal/engine/main.go`:

```
status: walk snapshots: plugin socket <fixture>/sock is missing or not a socket (is `serve` running?): stat <fixture>/sock: no such file or directory
```

C++ exits 0. Its `cmd_status` path must use the same service/snapshot walk and
return that failure.

`ps -config <fixture>/config.json` exits 1 in Go. `ps` in
`internal/engine/git_source.go` reaches the same plugin endpoint and records:

```
plugin socket <fixture>/sock is missing or not a socket (is `serve` running?): stat <fixture>/sock: no such file or directory
```

C++ exits 0.

`list -config <fixture>/config.json` exits 1 in Go. The dispatcher in
`internal/engine/main.go` calls `list` in `internal/engine/gc.go`; its snapshotter
connection returns the same socket error as `ps`. C++ exits 0.

## Invalid ordinary command arguments

With positional `x`, Go and C++ both exit 2 but emit separately generated records.
The C++ text matches Go after volatile fields are masked, so the probe's only
observed difference here is the independently generated request/invocation IDs;
this is not a filesystem-read behavior.

* `logs` is dispatched by `internal/engine/main.go` and rejects `x` with
  `logs takes -project P (its last 200 records) or one request id (all its records and its transcript)`.
* `explain` is dispatched by `internal/engine/main.go` and `internal/engine/explain.go`
  rejects `x` with `explain takes one request id (12 hex digits), or one full commit id`.

A future ordinary-command slice should construct a live Go-compatible service
fixture for `status`, `ps`, and `list`, then port the snapshotter/service endpoint
path rather than changing this fs-read probe.

## Operator format-gate dispatch

The direct `wscore_control` operator path calls `run_pause`, `run_resume`,
`run_project`, and `run_generation` in `cpp/core/commands_ops.cpp`; request
children reach `request_main` in `cpp/core/commands.cpp`. Both paths currently
perform a format gate. Go has one gate in `internal/engine/main.go` before its
command dispatch, after each command's flags parse and config load.

A direct attempt to route the operators to `request_main` established why the
refactor cannot be a mechanical call-site replacement: `pause -bad` changed
from Go's and the direct C++ path's exit 2 flag usage to request_main's exit 1
`no config` failure, because request_main has no early parser for pause,
resume, project, or generation. The same issue affects their argument ordering.
The owning slice must factor a shared dispatch that parses each operator's flags
before config loading, performs exactly one format gate, and then calls the
operator body. Until then, `commands_ops.cpp` retains its direct-path gate and
request_main retains its request-child gate.
