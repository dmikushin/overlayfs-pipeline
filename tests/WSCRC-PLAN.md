# WSCRC `run-container` bridge port plan

## Scope and oracle

This slice ports Go's hidden `workspace run-container` command (item 14 of
`tests/WSCLI-PLAN.md`), the container unit's ExecStart. The Go reference is:

- dispatch: `internal/engine/workspace_command.go:96-99`, credential check
  `internal/engine/workspace_command.go:53-55`;
- argument parsing and the bridge: `internal/engine/workspace_bridge.go:36-440`;
- helpers: `internal/engine/workspace_up.go:48-83` (`workspaceRuntimeDir`,
  `workspaceBwrapBin`, `workspaceReleaseBwrap`), `workspace_up.go:619-623`
  (`removeIfExists`), `internal/engine/workspace.go:141-158`
  (`loadWorkspaceRecord`), `workspace.go:285-313` (`workspaceCacheSocket`),
  `workspace.go:488-523` (`workspaceService`, `workspaceFolders`),
  `internal/engine/workspace_call.go:14-30` (`workspaceCall`),
  `internal/engine/daemon.go:39-40,1539-1560` (`controlEnv`, `controlPath`,
  `dialControl`), `internal/engine/main.go:109-145,173-201` (signal context,
  log line, exit code).

The oracle is the Go `cmd/workspace` binary built from the same tree. The
checked-in golden `cpp/tests/goldens/wscli-go.golden.json` is recorded by
`tests/wscli_record.py --record`. For `run-container` cases the recorder stands
in for the service (a test-owned Unix socket that answers `folder -op lease`,
`folder -op ls -json` and `folder -op unlease`, with the lease pid filled from
`SO_PEERCRED` because the Go bridge checks it against its own pid) and puts a
fake `bwrap` in `case_root/bin` (first in `PATH`) that records its argv, its
environment and a copy of the document file it was handed. The Go bridge is
run only against those stand-ins: no real bwrap, container, unit or `/run`
socket is touched.

### What the bridge actually builds (brief items mapped to this tree)

The Go bridge in this tree does not build `--unshare-*`, env, uid/gid or
capability argv for bwrap. Verified by reading `workspace_bridge.go:381-387`
and searching `internal/engine/workspace*.go` for `unshare`, `cap` and
`unsetenv` (no match: the only `options` entries the bridge appends are `bind`
and `ro-bind`, `workspace_bridge.go:287,309-311,325`):

| Brief item | Where it lives in Go |
|---|---|
| bwrap argv | `exec.Command(bwrapBin, runFile)` (`workspace_bridge.go:382`): exactly two words, the bwrap binary and `<runtime>/NAME.yml`; stdio inherited (`:387`); `Setsid: true` (`:386`) |
| mounts/binds | appended to the native document's `options` in `workspaceRunDocument` (`workspace_bridge.go:266-330`): `bind` upper at each attachment target, `bind` repository and `ro-bind` `/git-store/objects` for the git worktree, `ro-bind` cache socket |
| env | inherited unchanged by `exec.Command` (`cmd.Env` unset, `workspace_bridge.go:382-387`); the only env change is `os.Setenv("BUILD_SNAPSHOTTER_CONTROL", rec.ControlSocket)` when the record names one (`:65-67`) |
| `--unshare-*`, uid/gid, cap drops, working dir | not built by the bridge; the native document from the container file is passed through to bwrap, which parses and enforces it (`README.md:108-112`, `WORKSPACE-SPEC.md:67,100-101`, the fork in `third_party/bubblewrap`) |
| up pid marker | `--up-pid` is opened with `pidfd_open` and polled (`workspace_bridge.go:118-136`); the `go` marker is the fifo/stream `<runtime>/NAME.go` read until its text starts with `go\n` (`:110-149`) |
| started marker | `<runtime>/NAME.ready`, written 0600 with the bridge's own pid and newline right after bwrap starts (`workspace_bridge.go:400-404`), and the run document `<runtime>/NAME.yml` removed on return (`:93`) |
| signals forwarded | `SIGINT` ignored (`:391-392`); `SIGTERM` and `SIGHUP` notified into a channel and turned into `SIGTERM` to the child, first stop signal remembered (`:393-395,409-425`); `ctx.Done()` (main's `SIGINT`/`SIGTERM` context, `main.go:113`) also sends `SIGTERM` |
| exit status | child exit 0 -> 0, child exit N -> N (`exec.ExitError.ExitCode`), bridge stopped by signal S -> `128 + S` (`:426-438`), returned as `exitStatus` (no error log, `main.go:117-123,187-196`) |
| log lines | failures return `fmt.Errorf` messages logged once by `Main` as the slog line `component=workspace op=workspace ... exit=N` (`main.go:130`, C++ `report_workspace_error`, `client_main.cpp:69-79`); lease renewal/unlease/run-file removal failures print plain `workspace: ...` lines to stderr (`workspace_bridge.go:188,222`, `workspace_up.go:621`) |

## C++ status before this slice

`workspace_frontend` rejects the word (`cpp/client_main.cpp:2442-2448`):
`workspace "run-container" route is excluded from this control-client slice`,
exit 2. Nothing of the bridge exists in C++ yet. Reusable pieces:

- Go flag parsing and its failure text: `ws::goflag::FlagSet`
  (`cpp/core/goflag.hpp`, `cpp/core/goflag.cpp:315-430`), `flag_failure_output`
  (`cpp/client_main.cpp:2254-2256`), `report_workspace_error`
  (`cpp/client_main.cpp:69-79`);
- control calls: `ws::control::call` (`cpp/core/control_client.cpp`),
  `workspace_call` / `workspace_service` / `workspace_folders`
  (`cpp/client_main.cpp:315-568`);
- records: `ws::load_workspace_record` (`cpp/core/workspace_record.cpp`),
  `workspace_record_read_error` (`cpp/client_main.cpp:1712-1720`);
- runtime dir and mkdir: `workspace_runtime_dir`, `go_mkdir_all_0700`
  (`cpp/client_main.cpp:768-822`);
- JSON: `ws::json::Value` / `parse` / `dump` (`cpp/core/json_go.hpp`), Go
  escaping and number text, but object keys in insertion order, not Go map
  order;
- spawn: `ws::sysx::spawn_inherited_session` (`cpp/core/sysx.cpp:136-193`),
  setsid, inherited stdin/stdout/stderr, PATH lookup through `execvp`;
- attach/write helpers: `ws::join_path`, `ws::clean_path`
  (`cpp/core/path_util.cpp:443`);
- cache socket resolution is NOT ported: `cpp/core/workspace_cache.cpp:43-68`
  only has the `cache create` variant of the socket stat.

## Steps

### Part 1 — this slice (steps 1-9)

1. **Dispatch, flags and usage** — Go `workspace_command.go:96-99`,
   `workspace_bridge.go:36-51`.
   C++ status: rejected as excluded (`client_main.cpp:2442-2448`).
   Fix: replace the rejection with `workspace_run_container_command(args)`:
   `FlagSet("workspace run-container", ContinueOnError)` with `Int("up-pid",
   0, "the pid of the up that started this bridge")` and `String("bwrap", "",
   "the bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release,
   else bwrap)")`; on parse failure write `flag_failure_output` to stderr and
   `report_workspace_error(flags.error(), 2)`; if `NArg() != 1 || upPid <= 0`
   report `workspace run-container needs --up-pid PID and one container name`,
   exit 2.
   Go-recorded cases: `rc-empty`, `rc-help`, `rc-unknown-flag`,
   `rc-flag-novalue`, `rc-up-pid-zero`, `rc-two-names`.

2. **bwrap binary resolution** — Go `workspace_up.go:59-83`;
   `TestWorkspaceReleaseBwrap` (`workspace_up_test.go:623-655`).
   C++ status: not ported.
   Fix: `workspace_bwrap_bin(flag)` — the flag value, else non-empty
   `$BWRAP_BIN`, else `<dir of /proc/self/exe>/bin/bwrap` when `stat` says it is
   not a directory and has any execute bit, else `"bwrap"`.
   Go-recorded cases: `rc-simple` (PATH lookup), `rc-bwrap-flag` (`--bwrap`
   absolute), `rc-bwrap-env` (`BWRAP_BIN`).

3. **Record load, caller check, control socket** — Go
   `workspace_bridge.go:56-67`, `workspace.go:141-158`.
   C++ status: record loader ported; bridge check not ported.
   Fix: load the record by name; on a load error report the record-path error
   the way `workspace_record_read_error` does, exit 1; when the record is
   absent or `uid != getuid()` report `workspace: bridge NAME: no record of
   this caller`, exit 1; when `rec.control_socket` is non-empty set
   `BUILD_SNAPSHOTTER_CONTROL` to it before any control call.
   Go-recorded cases: `rc-no-record`, `rc-other-uid`, `rc-control-socket`
   (record socket wins over a different environment value; the bridge's
   requests reach the recorder and bwrap's environment shows the record's
   socket).
   Later cases: `rc-record-invalid` (Go's record parse error text).

4. **Handshake fifo and up pid** — Go `workspace_bridge.go:105-150`,
   `workspace_up.go:48-55`.
   C++ status: `workspace_runtime_dir` ported (`client_main.cpp:811-822`);
   handshake not ported.
   Fix: runtime dir error as returned; open `<runtime>/NAME.go` with
   `O_RDONLY|O_NONBLOCK|O_CLOEXEC`, error
   `workspace: bridge NAME: the handshake fifo PATH: ERRNO`; `pidfd_open(upPid)`
   error `workspace: bridge NAME: workspace up (pid PID) is gone before the
   start`; poll both descriptors (1000 ms), pidfd readable ->
   `workspace: bridge NAME: workspace up (pid PID) exited before it released
   the start`, fifo read accumulating bytes until the seen text starts with
   `go\n`; read error other than EAGAIN ->
   `workspace: bridge NAME: the handshake fifo: ERRNO`; poll error other than
   EINTR -> `workspace: bridge NAME: waiting for the start: ERRNO`.
   Go-recorded cases: `rc-simple` (a regular `c1.go` holding `go\n` and the
   harness pid as `--up-pid`; the upstream up creates the fifo, the bridge
   reads both the same way), `rc-no-fifo` (missing `c1.go`: the errno-text
   line above).
   Later cases: `rc-up-gone`, `rc-poll-error`, `rc-go-cancelled`.

5. **Folder lease hold and release** — Go `workspace_bridge.go:72-85,152-224`,
   `workspace.go:488-504`.
   C++ status: `workspace_service` ported (`client_main.cpp:362-383`);
   lease hold not ported.
   Fix: before the document, for each attachment in order call
   `folder -op lease -id FOLDER -pid <own pid> -label workspace:NAME -json`
   through `workspace_service`; wrap a call failure as
   `workspace: folder FOLDER: lease refused: <service failure>` and a decode
   failure as `workspace: folder FOLDER: the lease reply: <why>`; keep the
   returned `lease.idle_seconds`; release in reverse order with
   `folder -op unlease -id FOLDER -pid <own pid>` ignoring its exit status and
   printing `workspace: folder FOLDER: unlease: <error>` on a call failure.
   Go-recorded case: `rc-simple` (observed request order `lease`, `ls`,
   `unlease` with the bridge's own pid and label, on a record whose lease reply
   has `idle_seconds: 0`).
   Later cases: `rc-lease-refused`, `rc-lease-no-json`, `rc-lease-bad-json`,
   `rc-lease-renew`, `rc-lease-renew-fail`, `rc-unlease-fail` (renewal thread
   every `max(idle/3 s, 500 ms)`, stderr renewal line at
   `workspace_bridge.go:188`).

6. **Run document** — Go `workspace_bridge.go:226-330,332-376`,
   `workspace.go:507-523`.
   C++ status: JSON values, path join/clean ported; document build, decode of
   the `ls` views and the git worktree selection not ported.
   Fix (Part 1, simple record): parse `rec.native` as a JSON object; take
   `options` if it is an array (else an empty list), append `{"bind":[mount,
   target]}` for each attachment after checking its `ls` view carries a mount
   and the lease (pid == own pid, live) with Go's two refusal sentences; find
   the git worktree from the options' last `chdir` (single git base, or chdir
   equal to or under its target), append `{"bind":[repo_mount, repo]}` and
   `{"ro-bind":[join(source,"objects"), target+"/objects"]}` after the
   missing-repository-mount and overlap refusals; serialize with Go map
   semantics (keys sorted at every object level, `ws::json` escaping, no
   spaces), `options` always present (`null` when empty).
   Go-recorded case: `rc-simple` (fake bwrap captures the `NAME.yml` bytes:
   native `ro-bind`/`chdir` options followed by the attachment bind, repository
   bind and `/git-store/objects` ro-bind, in Go's exact bytes).
   Later cases (Part 2, step 11): overlay-only and git-beside-overlay binds
   (`workspace_up_test.go:693-766,808-860`), multiple git bases, the overlap
   refusal, missing mount/unleased/missing repository mount refusals,
   `rc-native-number` (Go `map[string]any` turns native numbers into float64:
   measured `9007199254740993` -> `9007199254740992`, `1e21` -> `1e+21`),
   `rc-native-invalid`, `rc-options-not-array`, `rc-no-native` (`options:null`),
   and the cache socket ro-binds with `workspaceCacheSocket`
   (`workspace.go:285-313`, C++ port needed in `workspace_cache.cpp`).

7. **Run file and READY markers** — Go `workspace_bridge.go:87-102,400-404`,
   `workspace_up.go:619-623`.
   C++ status: runtime dir ported; markers not ported.
   Fix: write `<runtime>/NAME.yml` = document + `\n`, 0600, error
   `workspace: bridge NAME: writing PATH: ERRNO`; after bwrap starts write
   `<runtime>/NAME.ready` = `<own pid>\n`, 0600, error
   `workspace: reporting READY in PATH: ERRNO` with the child killed and
   waited; remove the run file on every return, printing
   `workspace: removing PATH: ERRNO` if the removal fails for another reason
   than ENOENT.
   Go-recorded cases: `rc-simple` (ready file content normalized to `PID\n`;
   `c1.yml` absent from the final disk snapshot; document captured by bwrap),
   `rc-simple-exit`.
   Later cases: `rc-ready-fail` (a directory named `c1.ready`).

8. **Sandbox start, argv/env and exit status** — Go
   `workspace_bridge.go:378-440`, `sysx.cpp:136-193`.
   C++ status: `sysx::spawn_inherited_session` provides setsid, inherited
   stdio and `execvp`; no signal handling and no Go exec error text.
   Fix: run `spawn_inherited_session(bwrap_bin, {run_file})`; map a start
   failure to Go's exec error (`exec: "NAME": executable file not found in
   $PATH` for a bare name not found, `fork/exec PATH: ERRNO` otherwise) inside
   `workspace: spawning BWRAP: <go error>`; ignore `SIGINT`; install
   `SIGTERM`/`SIGHUP` handlers; wait for the child while forwarding the first
   stop signal (and any later one) as `SIGTERM` to the child; return
   `128 + signal` when stopped, the child's exit code when it exits
   (signaled child -> Go `ExitCode()` -1), and no error line for exit statuses
   (`main.go:187-196`); restore the signal dispositions. Inherited environment
   and cwd unchanged.
   Go-recorded cases: `rc-simple` (fake bwrap log: argv[1] is the run document
   path; the environment is the harness environment with `PWD`, `SHLVL`, `_`
   added by the script interpreter), `rc-simple-exit` (exit 3, empty stderr),
   `rc-no-bwrap` (`workspace: spawning bwrap: exec: "bwrap": executable file
   not found in $PATH`, exit 1, after lease/ls and with no ready file).
   Later cases: `rc-sigterm` (143), `rc-sighup` (129), `rc-sigint` (ignored,
   sandbox's own exit), `rc-child-signaled`, `rc-spawn-enoent-path`.

9. **Recorder support and goldens** — `tests/wscli_record.py`.
   Fix: `rc-` cases are local cases with `case_root/bin` first in PATH unless
   the case overrides PATH; a fake `bwrap` script writes `argv=<...>` per
   argument, sorted `env:` lines and `doc:` + the run document to
   `case_root/bin/bwrap.log`, exits with the case's status; rule `stdout`
   strings substitute `@PEER_PID@` from `SO_PEERCRED`; `@HARNESS_PID@` in the
   args is the recorder process pid; observed result adds `bwrap` (normalized
   log), `ready` (ready file content with the bridge pid replaced by `PID`) and
   keeps `requests`, `disk`, `stdout`, `stderr`, `exit`. Golden re-recorded
   from Go `cmd/workspace`; existing 425 cases must stay byte-equal.

### Part 2 — later steps (not in this slice)

10. **Lease renewal and lease error lines** — `workspace_bridge.go:165-224`;
    cases `rc-lease-renew`, `rc-lease-renew-fail`, `rc-lease-refused`,
    `rc-lease-bad-json`, `rc-unlease-fail`.
11. **Full run document: overlays, multiple gits, refusals, caches** —
    `workspace_bridge.go:266-376`, `workspace.go:285-313`; C++ needs
    `workspace_cache_socket` in `cpp/core/workspace_cache.cpp` and Go decode
    error texts for the `ls` reply; cases `rc-overlay-only`,
    `rc-git-beside-overlay`, `rc-multi-git`, `rc-worktree-chdir` (refusal),
    `rc-overlap`, `rc-no-mount`, `rc-unleased`, `rc-no-repo-mount`,
    `rc-cache-bind`, `rc-cache-missing`, `rc-cache-changed`,
    `rc-ls-bad-json`, `rc-ls-non-json`.
12. **Native document fidelity** — `workspace_bridge.go:266-273,328-329`;
    number conversion to Go float64 text and Go's JSON decode errors for
    non-object native documents and wrong-typed views; cases `rc-native-number`,
    `rc-native-invalid`, `rc-native-not-object`, `rc-options-not-array`,
    `rc-no-native` (`{"options":null}`).
13. **Signals, cancellation and marker/write failures** —
    `workspace_bridge.go:391-438`, `main.go:113-140`; C++ signal context and
    its `cancelled` info line, SIGINT ignore vs main's NotifyContext,
    write-failure paths of yml/ready; cases `rc-sigterm`, `rc-sighup`,
    `rc-sigint`, `rc-child-signaled`, `rc-ready-fail`, `rc-yml-write-fail`.
14. **Record and handshake failure matrix** — `workspace_bridge.go:56-150`;
    cases `rc-record-invalid`, `rc-up-gone`, `rc-handshake-blocked`
    (`XDG_RUNTIME_DIR` blocked), `rc-state-blocked`, `rc-home-missing`.
