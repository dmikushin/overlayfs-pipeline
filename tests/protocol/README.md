# Control-socket protocol

Recorded from the Go Workspace service so a later service can be checked
request by request. Every claim cites the line that makes it. The recordings
in this directory are what that service answered on a temporary socket; they
are not a description of `/run/overlayfs-pipeline/control.sock`.

The daemon is `workspaced`. A client is the same engine reached as `workspace`,
or any process that speaks this socket. Operators do not use the socket for
operator commands: they run `workspaced COMMAND -config FILE` as the service
user (`daemon.go:45-49`, `main.go:232-247`).

## Connection

- Unix domain stream socket. The path is the daemon's `-control`
  (`daemon.go:459`, `daemon.go:341-345`). Mode `0660` (`daemon.go:345`).
- The daemon takes the peer's credentials with `SO_PEERCRED`
  (`daemon.go:836-843`). The uid and pid in the request come from that, never
  from the JSON (`daemon.go:1232-1239`). A connection with no credentials is
  closed with no reply (`daemon.go:511-515`).
- One request per connection. `handle` reads one line, writes one reply, and
  closes (`daemon.go:1067-1119`, `daemon.go:1068`).

## Request

One JSON object, then a newline, in the same `sendmsg` as the descriptors
(`daemon.go:1551-1557`, `daemon.go:971-1038`).

```json
{"argv":["status"],"quiet":true,"tips":["..."]}
```

| field | meaning | source |
| --- | --- | --- |
| `argv` | command and its arguments, as the client typed them | `daemon.go:205-206` |
| `quiet` | omit the request-id line on the client's stderr | `daemon.go:207-209`, `ops.go:99-106` |
| `tips` | agent channel only; `call` does not send it | `daemon.go:210-213`, `daemon.go:1526-1527` |

Limits: the line is at most `maxRequest` = 64 KiB (`daemon.go:41`,
`daemon.go:1027-1028`). A line with no newline, or a connection that closes
first, is refused with the byte count (`daemon.go:1012-1025`). JSON that does
not parse is refused (`daemon.go:1031-1033`). Bytes after the newline in the
same read are not a second request (`daemon.go:1031`).

### Descriptors

`SCM_RIGHTS`, in this order (`daemon.go:29-32`, `daemon.go:1551-1554`,
`daemon.go:1246`):

1. stdin
2. stdout
3. stderr
4. extras, in the order the command's flags name them

At least the three stdio descriptors are required (`daemon.go:1035-1037`).
More than `maxDescriptors` = 6 in one message is refused; the daemon's control
buffer is `CmsgLen(6*4)`, and `MSG_CTRUNC` is a refusal, not a short accept
(`daemon.go:42`, `daemon.go:976-981`, `daemon.go:1001-1010`). Received
descriptors are close-on-exec (`daemon.go:976-978`).

`up` puts the project file on descriptor 3 of the command (`-file-fd 3`); a
pack or a tar is descriptor 4; submodule packs are descriptor 5
(`daemon.go:93-96`). `folder` puts a pack on descriptor 3 when `-objects-fd 3`
is set (`daemon.go:125-128`). The flag's number is the command's descriptor
number, not a name.

### What does not travel

The client's environment is not in the JSON and not in the ancillary data.
`controlRequest` has `argv`, `quiet` and `tips` only (`daemon.go:205-214`).
The command process is given the daemon's own environment after `scrubEnv`,
plus these variables set by the daemon (`daemon.go:1232-1242`):

| variable | value |
| --- | --- |
| `BUILD_SNAPSHOTTER_PEER_UID` | peer uid from `SO_PEERCRED` |
| `BUILD_SNAPSHOTTER_PEER_PID` | peer pid (`daemon.go:1041-1042`) |
| `BUILD_SNAPSHOTTER_PEER_CMDLINE` | `/proc/<pid>/cmdline` at arrival (`daemon.go:1046-1054`) |
| `BUILD_SNAPSHOTTER_DAEMON_PID` | daemon pid (`identity.go:196`) |
| `BUILD_SNAPSHOTTER_REQUEST` | the request id (`explain.go:28-29`) |
| `BUILD_SNAPSHOTTER_REQUEST_QUIET` | `1` when `quiet` is set (`explain.go:32-33`) |

A release build drops every variable whose name contains `_TEST_`
(`hooks_release.go:21-32`). A testhooks build keeps them
(`hooks_test_build.go:32-34`). The corpus was recorded with a testhooks
`workspaced`, and no `_TEST_` variable was set, so that difference is not in
the recordings.

The client finds the socket in `$BUILD_SNAPSHOTTER_CONTROL`, else
`/run/overlayfs-pipeline/control.sock` (`daemon.go:39-40`, `daemon.go:1500-1520`).
A testhooks build of `workspace` refuses the live default
(`daemon.go:1508-1520`). The corpus dials its temporary socket directly and
does not use that default.

## Reply

One JSON object and a newline (`daemon.go:1080-1092`, `daemon.go:1563-1573`):

```json
{"exit":0,"error":"...","request":"0123456789ab","folder_head":["..."]}
```

| field | meaning | source |
| --- | --- | --- |
| `exit` | relayed command status, or a refusal code | `daemon.go:216-217` |
| `error` | set only when the daemon itself refused, before or instead of a command | `daemon.go:218`, `daemon.go:1082-1088` |
| `request` | 12 hex digits, chosen by the daemon (`explain.go:42`) | `daemon.go:219`, `daemon.go:1072-1081` |
| `folder_head` | agent channel only; the control-socket reply path does not set it | `daemon.go:220-223` |

The reply is written with a deadline of `request_timeout_seconds`
(`daemon.go:1076-1091`). A client that never reads cannot hold the handler
past that.

A socket-layer refusal puts the text in `error`. It does not write that text
to the stderr descriptor (`daemon.go:1115-1117`). The client library, after it
parses the reply, prints it on its own stderr (`daemon.go:1574-1575`). The
recordings are the reply and the bytes that arrived on the descriptors, which
is what a new service has to reproduce. They are not the library's print.

The reply fields are recorded as parsed from that line (`reply.request`,
`reply.exit`, `reply.error`). The descriptor bytes are recorded after
normalization, so for JSON they are not byte-for-byte. On each line of stdout
or stderr that starts with `{` or `[`, `normalizeJSONValues`
(`protocol_corpus_test.go:472-491`) parses it and re-marshals it
(`marshalCorpus`, `protocol_corpus_test.go:462-470`): object keys in sorted
order as Go maps sort them, and no HTML escaping, so `<`, `>` and `&` stay
literal instead of becoming `\u003c`, `\u003e` and `\u0026`. It then replaces
the value of every volatile key with `<key>` (`blankVolatile`,
`protocol_corpus_test.go:493-508`, over `corpusVolatileKeys`,
`protocol_corpus_test.go:408-416`). A line that does not parse as JSON is left
alone. Output that is not JSON, such as the log line of a refusal on stderr,
is therefore recorded literally, apart from the `<tmpdir>`, `<request-id>`
and `key=<key>` placeholders (`corpusNormalize`, `protocol_corpus_test.go:421-432`).

A command that runs reports its own errors on the stderr descriptor. The reply
then has `exit` equal to that process's status and an empty `error`
(`daemon.go:1336-1337`). The first process of the request also prints
`workspaced: request <id> (explain: workspaced explain <id>)` unless `quiet`
is set (`ops.go:99-106`).

## Exit codes

Declared in `ops.go:26-31`. `exitCode` maps an error to one of them
(`main.go:185-200`).

| code | name | when the socket path uses it |
| --- | --- | --- |
| 0 | success | the command exited 0 (`daemon.go:1337`) |
| 1 | `exitFailure` | the command failed, or the daemon could not start it (`daemon.go:1252`, `daemon.go:1275`, `main.go:200`) |
| 2 | `exitUsage` | the request did not pass `checkRequest`, the framing did not parse, or the command rejected its arguments (`daemon.go:1115-1117`, `main.go:193-194`) |
| 75 | `exitTempfail` | retry later: the daemon is not serving yet (`daemon.go:1107-1109`), the admission cap is hit (`daemon.go:518-522`, `daemon.go:1134-1136`), the store is lost (`daemon.go:1184-1186`), space admission refused (`daemon.go:1221-1223`), or an `up` mount check returned a `refusal` (`daemon.go:1196-1201`). Also every request while the on-disk state is unusable (`daemon.go:548-564`) |
| 78 | `exitConfig` | declared (`ops.go:31`). No control-socket path in `daemon.go` writes it |
| 128+signal | killed | the supervisor died by a signal (`daemon.go:1321-1323`), or the client hung up and the command was killed (`daemon.go:1304-1307`) |

A command's own status is relayed as-is (`daemon.go:226-230`, `daemon.go:1337`).
Exit 75 is a refusal that changed nothing; a failure after a mutation is 1,
not 75 (`git_source.go:507` states that rule for `up`).

## Commands a client may ask for

`clientCommands` (`daemon.go:50`):

`up`, `down`, `ps`, `config`, `logs`, `explain`, `project`, `status`, `list`,
`head`, `sweep`, `folder`.

Anything else is exit 2, with the allowed list in the error
(`daemon.go:137-139`). An empty `argv` is exit 2 (`daemon.go:134-135`).

Each allowed command is checked against `requestSchemas` before a process
starts (`daemon.go:86-130`, `daemon.go:132-202`): unknown flags, a second copy
of a flag, a value that fails its pattern, a missing required flag, a `--`,
a positional argument the schema does not take, and a descriptor count other
than the schema's `extra` are all exit 2. `sweep -apply` and
`sweep -everything` are not in that schema (`daemon.go:122-123`), so a client
cannot ask for them.

Operator-only, run as the service user with `-config`, not through the socket
(`daemon.go:45-49`): `serve`, `init`, `run`, `pin`, `restore`, `remove`,
`archive`, `pause`, `resume`, `root NAME SNAPSHOT`, and `sweep -apply` /
`sweep -everything`. The socket does not have a second credential check for
these. The allow-list is the check. Any peer uid that can connect and sends
`run` gets the same exit 2.

Read-only commands, admitted from the read-only pool first
(`daemon.go:846-848`): `status`, `ps`, `logs`, `config`, `list`, `head`,
`project`. The others take a general slot.

## How a client sends it

`workspaceCall` (`workspace_call.go:14-32`) calls `call`, which sends
`controlRequest{Argv: argv}` with the caller's stdin, a temporary file as
stdout, and the caller's stderr (`daemon.go:1526-1527`). `workspace` commands
that still go through this program (`ps`, `down`, `logs`, and the others via
`relay`) use that path (`project.go:625-654`, `main.go:209-243`).

## Recordings

`<case>.golden` is one request. `PROTOCOL_CORPUS_UPDATE=1` rewrites them.
Volatile values are replaced by the key that holds them, or by the exact path
or pid the run produced, never by a pattern that would match an arbitrary
token in the output. The placeholder is the key name in angle brackets
(`<daemon_pid>`, `<tmpdir>`, `<request-id>`).

`status` is recorded as `status -json`: the text form prints a Go map of the
host (free bytes, cgroup pids) that is not the protocol. `logs` is recorded
as a lookup of one id: with no id it prints the whole audit log, including
every earlier request of the same process. Keys blanked because they are the
build's git id or the host at that moment, not the socket: `release`,
`daemon_release`, `fs_avail_bytes`, `memory_current_bytes`,
`memory_limit_bytes`, `space`, `space_breakdown`, `quota`, and the time/pid/duration keys.

Both `config` and `logs` record the request child's failure path as well as
its output. `config` lists the stored project files of the corpus's empty
`projects` directory, so it prints nothing and exits 0. `logs` is asked for an
id no record carries, so the child finds neither a record nor a transcript and
exits 1: its stderr is the request banner and then the one ERROR record the
engine's deferred `logger.Error(err, "exit", code)` writes (`main.go:141-135`),
in slog's text format, where `time`, `invocation` and `pid` are volatile. The
same record goes to the audit log in slog's JSON format.

The C++ `logs` reads the records the way Go's `readAudit` does (the previous
log's rotations first, then the live log's, each oldest first; a line that
parses as a JSON object of the id) and prints each as `redactRecord` shows it
(`explain.go`): the line re-encoded with sorted keys, its `argv` already the
redacted object, and its volatile values replaced by the key's placeholder as
this corpus writes them. The reader also prints the transcript a recorded
request left (`# transcript <path>`, then the file's lines, the engine's own
log lines unredacted and a tool's output with an old exec's secrets hidden) and
the `# the command's output went to the client and is not retained` line of an
exec request. The C++ request child itself writes no transcript (its only
stderr is the banner and the records above); a transcript Go wrote is read back
by `logs ID` the same way.

The fixtures `w7d/` record what this corpus's daemon answers for `config
-project`, `logs ID` over rotated logs and a transcript, `logs -project` and
`logs -full-argv`, over one fixture directory (a stored project, rotation
`.3`, a legible exec record of an earlier release, a transcript, a malformed
line). `ExplainPort.MatchesTheGoDaemonOnTheSameFixture` runs the request child
over a copy of that directory and compares its exit, stdout and stderr with
the goldens. Measured on the daemon: `logs -full-argv ID` prints the records
with the full command lines from the argv file and puts the `full argv
disclosed` record in the audit log only (its stderr is the banner); a
`-full-argv` request whose argv file cannot be read exits 1 naming the file;
`config -project P` prints the stored project file, or `project P does not
exist on this service` (exit 1) when there is no record.

## Gaps

- Agent channel (`tips`, `folder_head`, a folder's private socket). `call` does
  not send `tips` (`daemon.go:1526-1527`), and `handle` does not set
  `folder_head`. Not exercised.
- Exit 78. Declared, never written by the socket path.
- A peer uid other than the daemon's own. `SO_PEERCRED` is the connecting
  process; this corpus connects as the same user. The allow-list does not
  consult the uid (`daemon.go:133-139`).
- Exit 75 from a lost store, a space refusal, or a not-yet-serving daemon.
  Those depend on host state or a race with startup. The one 75 recording is
  the admission cap (`refuse-busy`), which the test forces with
  `max_clients_per_uid`.
- `up` that publishes a base, and `down` of a base that exists. A publishing
  `up` needs a real source repository and mutates the store. The recording
  (`up`) is the socket path plus the command's own refusal: its project file
  names a path inside the pipeline's own directory, so the file is rejected
  before any source is read, exit 2, with `project file: path
  "<path>" overlaps the pipeline's directory <dir>` (`project.go:219`,
  raised as a usage error at `project.go:314` and `project.go:318`). The test
  sets `path` to `<tmpdir>/src/alpha` while `-project-path` is `<tmpdir>/src`
  (`protocol_corpus_test.go:127`, `protocol_corpus_test.go:354`). The
  no-source refusal (`git_source.go:128-130`) is not in the corpus.
- `sweep -apply` as an operator (with `-config`, not through the socket). The
  socket refusal is recorded; the operator command is not a socket request.
  The C++ request child runs the same command for both, so its `sweep` cases
  (`cpp/tests/control_sweep_test.cpp`) drive it with `-apply` directly.
- `sweep` over a store with removable snapshots. The corpus case's store has
  none (its dry run has no roots and no names), and the socket cannot carry
  `-apply` (`daemon.go:122-123`), so no recording shows names or a removal.
  Both are covered by the C++ tests against Go measured on this host: the
  Go probe `sweep rootname` over a populated store prints `alpha` and `beta`
  before the result line (socket shape, `main.go:540-544`), and the
  operator's `sweep -apply -config FILE rootname` prints the same two names
  and removes them (`cpp/tests/control_sweep_test.cpp`).
- In-process `daemon()` inside `go test` is not a usable harness. `engineBin`
  is the test binary (`main.go:151-156`); a request that passes `checkRequest`
  is exec'd as `request-supervisor` of that binary (`daemon.go:1227-1232`).
  The test binary's `TestMain` does not dispatch `request-supervisor`
  (`unit_test.go:33-62`), so the child hangs, and `Setsid`
  (`daemon.go:1260`) puts it outside the test's process group. The corpus
  starts `cmd/workspaced` and stops that pid.
