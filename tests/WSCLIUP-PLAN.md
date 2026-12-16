# WSCLIUP `workspace up -name/--name` container route port plan

## Scope and oracle

This slice ports Go's container form of `workspace up` (item 13 of
`tests/WSCLI-PLAN.md`): `workspace up -f FILE --name NAME [--bwrap BIN]`, the
route `workspace_command.go:88-95` selects when `flagBefore(args[1:], "name")`
is true. The Go reference is:

- dispatch: `internal/engine/workspace_command.go:37-64,88-95`,
  `internal/engine/daemon.go:233-243` (`flagBefore`);
- arguments and the command: `internal/engine/workspace_up.go:308-404`
  (`workspaceUpOptions`, `workspaceUpArgs`, `workspaceUp`),
  `workspace_up.go:408-414` (`workspaceUnitActive`);
- container file: `workspace_up.go:43-44` (`workspaceGitName =
  projectName`), `workspace_up.go:85-256` (`mounts`,
  `loadWorkspaceContainer`, `workspaceYAMLValue`, `workspaceMounts`);
- bwrap binary and native check: `workspace_up.go:48-83`
  (`workspaceRuntimeDir`, `workspaceBwrapBin`, `workspaceReleaseBwrap`),
  `workspace_up.go:258-306` (`workspaceCheckNative`, `workspaceBwrapCheck`,
  `workspaceExec`);
- reserve/unwind: `workspace_up.go:427-504` (`workspaceReserve`),
  `workspace_up.go:535-558` (`workspaceUnwind`);
- record, lock, folder id, cache socket and service calls:
  `internal/engine/workspace.go:29-138` (name, unit, record, state dir),
  `workspace.go:141-248` (load/save record, lock, folder id, control sockets),
  `workspace.go:251-313` (`workspaceStatSocket`, `workspaceCacheSocket`),
  `workspace.go:488-529` (`workspaceService`, `workspaceFolders`,
  `workspaceUnleaseFree`), `internal/engine/workspace_call.go:14-30`
  (`workspaceCall`);
- unit start and handshake: `workspace_up.go:448-583` (`systemd-run` argv and
  env, `workspaceRunUnit`, `workspaceUnitEnv`), `workspace_up.go:589-623`
  (`workspaceReleaseGo`, `removeIfExists`),
  `internal/engine/workspace_logs.go:25-48` (`workspaceLogPath`,
  `workspaceLogTail`), `internal/engine/workspace_unit.go:18-104`
  (`systemdVerb`, `workspaceUnitShow`, `workspaceStopUnit`,
  `workspaceSystemctl`, `workspaceUserTool`);
- bridge side (already ported in review, `swarm/WSCRC`):
  `internal/engine/workspace_bridge.go:36-440`.

The oracle is the Go `cmd/workspace` binary built from this tree (built with
`GO111MODULE=on`, because the machine environment has `GO111MODULE=off`). The
checked-in golden `cpp/tests/goldens/wscli-go.golden.json` is recorded by
`tests/wscli_record.py --record` (425 cases on `main`). Every new `up-name-*`
case runs Go and `wscore_client` with identical workspace arguments against a
fresh test-owned Unix control socket and scripted `systemctl`/`bwrap`
stand-ins under the case directory; no real unit, container, bwrap or `/run`
socket is touched.

### Facts measured on Go (not inferred from reading the code)

1. **No `workspaceUpUnit` function exists.** `git log --all
   -S'workspaceUpUnit'` is empty; the unit start is the second half of
   `workspaceReserve` (`workspace_up.go:448-503`) calling `workspaceRunUnit`
   (`workspace_up.go:573-583`). The brief's "unit file/argv/env written and
   `systemctl --user start`" does not match this tree: Go writes **no** unit
   file and never calls `systemctl start`. It starts a transient unit with
   `systemd-run --user --quiet --collect --unit=overlayfs-workspace-NAME.service
   -p Type=exec -p KillMode=mixed -p TimeoutStopSec=30
   -p StandardOutput=append:<runtime>/NAME.log
   -p StandardError=append:<runtime>/NAME.log -E ENV... <self> run-container
   --up-pid PID --bwrap BIN NAME` (`workspace_up.go:466-475,575-583`).
   `systemctl --user` is used only for `show` (`workspace_unit.go:25-27`) and
   `reset-failed` (`workspace_up.go:377`), and `stop` on unwind
   (`workspace_unit.go:48-60`).
2. **`NAME.yml` is written by the bridge, not by `up`.**
   `workspace_bridge.go:91-101` writes `<runtime>/NAME.yml`; `up` creates the
   `<runtime>/NAME.go` fifo and removes `<runtime>/NAME.ready`
   (`workspace_up.go:452-460`) and waits for the bridge to write it. The log
   path `<runtime>/NAME.log` is `workspaceLogPath` (`workspace_logs.go:25-31`).
3. **`up` has no other-uid refusal.** Unlike `logs` (`workspace_logs.go:70-72`)
   and `rm` (`workspace_rm.go:58-63`), `workspaceUp` loads `old` and never
   compares `old.UID` (`workspace_up.go:366-369`); it overwrites the record
   with `UID: os.Getuid()` (`workspace_up.go:388-396`) and restores `old` on
   failure (`workspace_up.go:548-556`). Probed with Go: a record holding
   `uid: 1001` was overwritten, folder creation refused, and the old record was
   back at exit with `native` re-indented to one space (`encoding/json`
   compacts and re-indents `json.RawMessage` under `SetIndent("", " ")`).
4. **Refusal texts probed with Go** (scratch probe
   `~/scratch/overlayfs-pipeline/swarm/wscliup/probe_socket*.py`):
   `workspace up needs -f FILE and --name NAME` (exit 2);
   `unexpected argument "extra"` (exit 2);
   `workspace: container name "C1" must match ^[a-z0-9][a-z0-9-]{0,47}$`
   (exit 1, checked before the file is read);
   `workspace: cannot read container YAML c1.yml: open c1.yml: ...` (exit 1);
   `workspace: c1.yml: container YAML must be a mapping` (empty, scalar, list);
   YAML syntax `workspace: cannot read container YAML c1.yml: yaml: line N: ...`;
   `workspace: c1.yml: YAML aliases, anchors and explicit tags are not supported`
   (anchor, alias, explicit tag, merge key); `workspace: c1.yml: invalid or
   duplicate mapping key "command"`; `workspace: c1.yml: unknown key volumes;
   use gits`; `workspace: container c1: the native configuration is refused:
   <trimmed combined output>`; `workspace: folder w... belongs to project
   other, not to git p`; `workspace: container c1 is already up (unit
   overlayfs-workspace-c1.service)`; ``folder create ... failed (exit 3): ``
   with the daemon refusal line `workspace: daemon refused folder (request
   r1): no such project` printed first; a second attachment's create refusal
   releases the first created folder (`folder -op release -id w...`).
5. **Extra YAML documents are ignored** (`yaml.Unmarshal` decodes the first
   document only): `command: [/bin/true]\n---\nother: 1\n` reaches the folder
   request. Quoted scalars keep their text; numbers stay their text.
6. **Record write order**: `saveWorkspaceRecord` runs before `workspaceFolders`
   (`workspace_up.go:428-431`); every failing path in Part 1 unwinds the
   record (`old` restored, or the file removed) so only `NAME.lock` remains on
   disk; the created record's bytes are observable only on a successful `up`
   (Part 2).

### Brief item map

| Brief item | Where in Go | Plan step |
|---|---|---|
| flag parsing/usage | `workspace_up.go:317-333` | 1 |
| container record and folder creation via control requests | `workspace_up.go:336-446`, `workspace.go:163-237,490-523` | 2-8 |
| unit argv/env (`systemd-run --user`, not a unit file or `systemctl start`) | `workspace_up.go:448-482,562-583` | 10 |
| `NAME.yml`/`NAME.ready` | `workspace_bridge.go:87-102,400-404`; `workspace_up.go:452-458,508-530` | 10-11 |
| output/exit codes | `workspace_up.go:402`; `main.go:123-140,173-190`; `workspace_command.go:53-55` | 1, 8, 9, 11 |
| refusal: duplicate name | active unit `workspace_up.go:374-376`; repeated mount name `workspace_up.go:241` | 4, 7 |
| refusal: unknown project | `folder create` error relayed by `workspaceService` (`workspace.go:497-499`) | 8 |
| refusal: busy | lock `workspace.go:213-227` | 7 |
| refusal: other uid | **no refusal in `up`**; measured overwrite + restore | 8 |

## C++ status before this slice

`workspace_frontend` parses `up -name/--name` flags and then rejects the route
(`cpp/client_main.cpp:2415-2426`, "workspace up container route is excluded
from this control-client slice", exit 2). Existing golden cases
`up-container-help` and `up-name-empty-help` pin the flag-parse refusal only.
Reusable C++ pieces:

- Go flag parsing and failure text: `ws::goflag::FlagSet`
  (`cpp/core/goflag.hpp`), `flag_failure_output` (`client_main.cpp:2254-2256`),
  `report_workspace_error` (`client_main.cpp:79-85`);
- control calls: `ws::control::call` (`cpp/core/control_client.cpp`),
  `workspace_call` (`client_main.cpp:315-353`), `workspace_service`
  (`client_main.cpp:362-390`), `workspace_folders` (`client_main.cpp:474-598`);
- records: `ws::workspace_state_home`, `ws::workspace_state_dir`,
  `ws::workspace_record_path`, `ws::load_workspace_record`,
  `ws::save_workspace_record`, `ws::workspace_record_bytes`
  (`cpp/core/workspace_record.{hpp,cpp}:714-808,654-712`), including Go's
  one-space indentation of `native` on rewrite;
- runtime/state dirs: `workspace_runtime_dir`, `go_mkdir_all_0700`
  (`client_main.cpp:768-822`), `workspace_command_state_dir`
  (`client_main.cpp:1698-1708`);
- systemctl: `workspace_user_tool_env`, `workspace_systemctl`,
  `workspace_unit_show`, `workspace_stop_unit`, `workspace_unit_active`
  (`client_main.cpp:1574-1673,1798-1824,2083-2085`);
- names: `name_ok` (`client_main.cpp:666-678`), `kProjectNameRule`
  (`:677-678`, 64 characters);
- JSON: `ws::json::Value` / `parse` / `dump` / `dump_indent`
  (`cpp/core/json_go.hpp`), Go HTML escaping, but object keys stay in insertion
  order, not Go map order;
- spawn: `ws::sysx::spawn_piped_session` (`cpp/core/sysx.cpp`), combined output
  with `merge_stderr=true`, setsid;
- cache: `ws::workspace_cache_create/rm/path` (`cpp/core/workspace_cache.cpp`);
  **`workspaceCacheSocket` is not ported** (only the `cache create` socket
  stat exists).

Not ported at all: container YAML decode and mount validation, bwrap binary
resolution and `bwrap --check`, cache socket resolution at `up`, the `up`
record/folder reserve and unwind.

## Steps

### Part 1 — this slice (steps 1-9)

1. **Dispatch, flags and usage** — Go `workspace_command.go:88-95`,
   `workspace_up.go:310-333`.
   C++ status: flag set present in `client_main.cpp:2415-2424`; rejection at
   `:2425`. Fix: replace the rejection with `workspace_up_name_command(args)`:
   `FlagSet("workspace up", ContinueOnError)` with `String("f", "", "the
   container file")`, `String("name", "", "the container's name")`,
   `String("bwrap", "", "the bwrap executable (default $BWRAP_BIN, then
   bin/bwrap of the release, else bwrap)")`; parse failure writes
   `flag_failure_output` to stderr and `report_workspace_error(flags.error(),
   2)`; `NArg() > 0` reports `unexpected argument ` + `go_quote(arg)` exit 2;
   empty `-f` or `--name` reports `workspace up needs -f FILE and --name NAME`
   exit 2. Then call `workspace_up(file, name, bwrap)`.
   Go-recorded cases: `up-name-no-file`, `up-name-empty-name`,
   `up-name-f-missing-value`, `up-name-unknown-flag`, `up-name-extra-arg`,
   `up-name-positional-first`, `up-name-equals` (parses, then reaches the file
   error). Go: `TestWorkspaceUpArgs` (`workspace_up_test.go:654-665`).

2. **Name rule and bwrap resolution** — Go `workspace_up.go:336-340,59-83`.
   C++ status: `name_ok` exists but `up`'s message is a plain error (exit 1,
   `workspace: container name %q must match ^[a-z0-9][a-z0-9-]{0,47}$`), not
   the usage errors of `rm`/`logs`; bwrap resolution absent. Fix: check the
   name first and return that text exit 1; `workspace_bwrap_bin(flag)`: flag
   value, else non-empty `$BWRAP_BIN`, else `<dir of /proc/self/exe>/bin/bwrap`
   when `stat` says it is not a directory and has any execute bit, else
   `"bwrap"`.
   Go-recorded cases: `up-name-bad-name-upper`, `up-name-bad-name-49`,
   `up-name-bad-name-leading-dash`, `up-name-bad-name-slash`;
   `up-name-check-missing` (`--bwrap ROOT/missing-bwrap`: `fork/exec ...: no
   such file or directory`); `up-name-check-bare-missing`
   (`BWRAP_BIN=nosuchbwrap`); `up-name-check-env-bwrap`
   (`BWRAP_BIN=ROOT/bin/bwrap`); `up-name-check-path-bwrap` (bare `bwrap`
   found in `PATH`).
   Go: `TestWorkspaceReleaseBwrap` (`workspace_up_test.go:623-651`); the
   release `<self>/bin/bwrap` candidate itself has no golden case because the
   test binaries have no sibling `bin/bwrap` (unit-level behavior only).

3. **Container file read and YAML decode** — Go
   `workspace_up.go:113-166,172-208`.
   C++ status: absent. Fix: `load_workspace_container(file)`:
   `os.ReadFile` error text `workspace: cannot read container YAML FILE:
   <PathError>`; parse YAML with libyaml's event API (`yaml_parser_parse`) so
   anchors, aliases and explicit tags remain visible (the document API
   resolves them away); map scanner/parser errors to yaml.v3's `yaml: ...`
   text as `project_yaml.cpp:318-336` does; refuse any alias, anchor or
   explicit tag with `YAML aliases, anchors and explicit tags are not
   supported`; a scalar is its text (never a number/bool), a sequence is an
   array, a mapping is an object and refuses a non-scalar or repeated key with
   `invalid or duplicate mapping key %q`; the first document only; the root
   must be one mapping else `workspace: FILE: container YAML must be a
   mapping` (empty and `null` input included); then refuse `volumes` with
   `workspace: FILE: unknown key volumes; use gits`.
   Go-recorded cases: `up-name-file-missing`, `up-name-file-dir`,
   `up-name-yaml-empty`, `up-name-yaml-null`, `up-name-yaml-list`,
   `up-name-yaml-syntax-flow`, `up-name-yaml-syntax-tab`,
   `up-name-yaml-anchor`, `up-name-yaml-tag`, `up-name-yaml-merge`,
   `up-name-yaml-dup-key`, `up-name-yaml-volumes`,
   `up-name-yaml-multidoc` (second document ignored, later refusal proves it).
   Go: `TestWorkspaceContainerParsing` (`workspace_up_test.go:252-318`),
   `TestWorkspaceUpRefusesTheOldVolumesKey` (`:323-334`).

4. **Mount lists and native document** — Go `workspace_up.go:97-106,137-165,
   215-256`; `workspace.go:38-63`.
   C++ status: absent. Fix: validate `gits`, `overlays` (name regex
   `^[a-z0-9][a-z0-9-]{0,63}$`, `project.go:56-58`) and `caches` (name regex
   `^[a-z0-9][a-z0-9-]{0,47}$`, `workspace.go:30`) with Go's exact sentences
   (`%ss must be a list`, `each %s has exactly name and target`, `invalid or
   repeated %s name %q`, `%s %s: target must be a canonical absolute path
   other than /`, `%s %s: overlapping mount target %q`); shared target list
   across the three lists, `gits` attachments before `overlays` attachments,
   kind `git`/`overlay`; delete `gits`, `overlays`, `caches` from the fields
   and serialize the remainder as Go's `json.Marshal(map[string]any)`: object
   keys sorted at every level, scalars as text, Go HTML escaping
   (`&`, `<`, `>`) — `ws::json::Value::dump` with sorted object construction.
   Go-recorded cases (bwrap stand-in logs the `--check` document):
   `up-name-mount-not-list`, `up-name-mount-not-map`, `up-name-mount-bad-name`,
   `up-name-mount-repeat-name`, `up-name-mount-target-rel`,
   `up-name-mount-target-root`, `up-name-mount-target-dot`,
   `up-name-mount-overlap`, `up-name-mount-overlay-rules`,
   `up-name-native-doc` (nested options, numbers, quotes, unicode, `<>&`,
   keys in input order different from sorted output).
   Go: `TestWorkspaceContainerParsing`, `TestWorkspaceOverlaysKeyNotInTheNativeDocument`
   (`workspace_up_test.go:775-798`).

5. **Cache socket resolution at up** — Go `workspace_up.go:346-352`;
   `workspace.go:241-313`.
   C++ status: `cache create`/`cache rm` ported; `workspaceCacheSocket` not
   ported. Fix: add `ws::workspace_cache_socket(name, where)` to
   `cpp/core/workspace_cache.cpp/.hpp`: read `<state>/overlayfs-pipeline/caches/
   NAME.json` (ENOENT: `workspace: %s: cache %s does not exist (workspace cache
   create)`; read/parse errors: `workspace: %s: cache %s: parse %s: %w` with
   Go's JSON error text); stat the recorded socket (`workspace: %s: socket %s
   is unavailable: %w`, `workspace: %s: %s is not a Unix socket`), resolve
   against `$BUILD_SNAPSHOTTER_CONTROL` and `/run/overlayfs-pipeline/control.sock`
   by resolved path or device+inode (`... is the storage service's control
   socket %s; a cache must be a separate service's socket`), require the
   recorded path resolve to itself and the inode match
   (`... is no longer the socket recorded by cache create; create the cache
   again`); `where` is the container file for `up` (`workspace: FILE: cache
   NAME...`) and `bridge NAME` for the bridge (Part 2).
   Go-recorded cases: `up-name-cache-missing`, `up-name-cache-record-bad`,
   `up-name-cache-record-type`, `up-name-cache-inode-type`,
   `up-name-cache-top-list`, `up-name-cache-socket-absent`,
   `up-name-cache-not-socket`, `up-name-cache-control-socket`,
   `up-name-cache-replaced`, `up-name-cache-ok` (stops at the next refusal).
   Go: `TestWorkspaceCacheRecordGolden` (`workspace_test.go:241-308`),
   `TestWorkspaceCacheRefusesControlSocket` (`:309-347`),
   `TestWorkspaceCacheRegistryCases` (`:348-433`),
   `TestWorkspaceCacheSocketReplaced` (`:434-460`).

6. **Native document check with `bwrap --check`** — Go
   `workspace_up.go:258-306`.
   C++ status: absent. Fix: `workspace_exec(program, args)` using
   `spawn_piped_session(..., merge_stderr=true)` with Go's exec error text
   (`exec: "NAME": executable file not found in $PATH` for a bare name not
   found; `fork/exec PATH: ERRNO` otherwise); `workspace_check_native`: runtime
   dir error raw; `CreateTemp` in `<runtime>` named `check-NAME-*.yml`, write
   `native + "\n"`, close, run `bwrap --check PATH`, remove the temporary
   (failure to remove ignored); start failure `workspace: container NAME: the
   native configuration could not be checked with BWRAP: <go error>`; nonzero
   exit `workspace: container NAME: the native configuration is refused:
   <trimmed combined output>`.
   Go-recorded cases: `up-name-check-refused` (multi-line output, trailing
   whitespace trimmed; `bin/bwrap.log` holds argv and the document text),
   `up-name-check-missing`, `up-name-check-bare-missing`,
   `up-name-check-env-bwrap`, `up-name-check-path-bwrap`,
   `up-name-check-ok-then-ls-fails` (exit 0, document captured, then a folder
   refusal), `up-name-runtime-blocked` (XDG_RUNTIME_DIR is a regular file;
   MkdirAll PathError).
   Go: `TestWorkspaceUpChecksBeforeReserving`
   (`workspace_up_test.go:361-395`).

7. **Lock, old record, unit state** — Go
   `workspace_up.go:359-377,408-414`; `workspace.go:141-158,213-227`;
   `workspace_unit.go:18-43`.
   C++ status: `load_workspace_record` ported; record lock is inline in
   `workspace_rm` (`client_main.cpp:2095-2122`); `workspace_unit_show` and
   `workspace_unit_active` ported. Fix: extract a shared
   `lock_workspace(name)` (state dir MkdirAll error, `open NAME.lock`
   `O_RDWR|O_CREAT|O_CLOEXEC` 0600, `flock LOCK_EX|LOCK_NB`, refusal
   `workspace: container NAME: another workspace up/down holds its lock`) and
   reuse it from `up`; load `old` with Go's record error text; `systemctl
   --user show -p ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState
   UNIT`; active/activating/deactivating/reloading refuse with `workspace:
   container NAME is already up (unit UNIT)`; ignore the `reset-failed` result
   (still called: `systemctl --user reset-failed UNIT`).
   Go-recorded cases: `up-name-state-blocked`, `up-name-home-missing`,
   `up-name-lock-busy`, `up-name-record-invalid`, `up-name-unit-active`,
   `up-name-unit-activating`, `up-name-unit-deactivating`,
   `up-name-unit-reloading`, `up-name-unit-error`, `up-name-unit-noactive`,
   `up-name-unit-error-notfound`, `up-name-unit-inactive` (systemctl log:
   `show`, `reset-failed`), `up-name-unit-failed`,
   `up-name-systemctl-missing` (`PATH=ROOT/tmp`).
   Go: `TestWorkspaceDownHeld` (`workspace_test.go:485-502`),
   `TestWorkspaceLockExcludes` (`:503-526`), `workspace_logs_test.go`,
   `workspace_rm_test.go:176-183` (other-uid record fixtures).

8. **Folder ids, record build, folder ls/create and unwind** — Go
   `workspace_up.go:379-401,427-446,535-558`; `workspace.go:234-237,490-523`.
   C++ status: `workspace_service`, `workspace_folders` and record save ported;
   folder id, reserve and unwind absent. Fix: folder id `w` +
   `hex(sha256(fmt.Sprintf("%d\x00%s\x00%s", uid, name, git)))[:20]`; build
   the record (name, uid, unit, native, attachments with computed folder,
   caches with resolved socket, control_socket =
   `$BUILD_SNAPSHOTTER_CONTROL` else `/run/overlayfs-pipeline/control.sock`
   from `daemon.go:1539-1544`, without the test-build refusal of
   `dialControl`); `ws::save_workspace_record`; `folder -op ls -json` through
   `workspace_folders`; per attachment: existing folder with a different
   project refuses `workspace: folder %s belongs to project %s, not to %s %s`
   (`kind()` defaults to `git`), same project continues without a create;
   missing folder sends `folder -op create -project GIT -id FOLDER -json`
   through `workspace_service`, and only a successful create appends to
   `created`; after the loop return a named not-yet-ported failure
   (`workspace: container NAME: the unit start is not yet ported`; Part 1 has
   no golden case that passes the loop). Unwind: for each created folder in
   order `folder -op release -id FOLDER` through `workspace_call` (error
   ignored); if `old` exists save it back, else remove `NAME.json` ignoring
   the removal error; return the original cause.
   Go-recorded cases: `up-name-ls-fails`, `up-name-ls-non-json`,
   `up-name-ls-bad-type`, `up-name-folder-other-project`,
   `up-name-folder-overlay-other-project` (`not to overlay o`),
   `up-name-create-refused`, `up-name-create-partial` (first create ok, second
   refused, `folder -op release -id FIRST` observed),
   `up-name-existing-then-refused` (first attachment's folder exists with the
   same project, second attachment's create refused: the first is skipped, not
   created), `up-name-record-restored-other-uid` (old `uid: os.getuid()+1`,
   **no** uid refusal, old restored; a record with no old one is removed on
   every failing path, observed by its absence in the disk snapshot).
   Go: `TestWorkspaceUpReservesAndStarts` (`workspace_up_test.go:400-455`),
   `TestWorkspaceUpUnwinds` (`:459-497`), `TestWorkspaceFolderID`
   (`workspace_test.go:528-535`).

9. **Recorder support and golden** — `tests/wscli_record.py`,
   `cpp/tests/goldens/wscli-go.golden.json`.
   Fix: `up-name-` cases are local cases (`TMPDIR`, `XDG_STATE_HOME`,
   `XDG_RUNTIME_DIR` under `case_root`, `ROOT` substitution in args) with
   `case_root/bin` first in `PATH`; the scripted `systemctl` fixture writes
   its argv log; a fake `bwrap` script writes its argv and the `--check`
   document text to `bin/bwrap.log`; setup helpers write container YAML,
   cache records with a real bound socket path and inode, old records, and
   hold the record lock for the busy case; observed result adds `bwrap`
   (normalized: root/case replacements and `check-NAME-<digits>.yml` ->
   `check-NAME-PID.yml`) and `systemctl`; golden re-recorded from Go
   `cmd/workspace --record`. All existing 425 cases must stay byte-equal.

### Part 2 — steps 10-12 ported in the next WSCLIUP commit, step 13 later

Measured on Go for these steps: a fresh `up` record writes `"attachments":
null` / `"caches": null` when the container names none (Go's nil slices),
while the file's `native` is re-indented one level inside the record and keeps
`json.Marshal`'s HTML escapes; `removeIfExists` on a non-empty directory
prints `workspace: removing PATH: remove PATH: directory not empty` (Go's
`os.Remove` falls back to `rmdir` after unlink's EISDIR).

10. **Handshake files, unit env and `systemd-run` argv** — Go
    `workspace_up.go:448-482,562-583,619-623`; `workspace_logs.go:25-31`.
    C++ status: **ported** (`remove_if_exists` with Go's unlink-then-rmdir
    operation, `workspace_log_path`, `workspace_log_tail`,
    `workspace_unit_env`, `workspace_run_unit`, `executable_path`,
    `HandshakeRemover`). Harness: fake `systemd-run` in `case_root/bin`
    logging argv, optionally setting the unit's state in
    `bin/systemctl.units` and starting the bridge stand-in; the observed
    `systemd_run` text normalizes the binary path to `SELF` and `--up-pid` to
    `PID`. Cases: `up-name-fifo-exists` (a non-empty directory `NAME.go`: two
    `workspace: removing ...` lines and the mkfifo EEXIST refusal),
    `up-name-systemd-run-missing`, `up-name-systemd-run-failed`,
    `up-name-simple` / `up-name-record-mixed` (argv and `-E` env recorded).

11. **Unit show, MainPID, leases, go-ahead and READY wait** — Go
    `workspace_up.go:484-530,589-616`.
    C++ status: **ported** (`workspace_release_go`, `workspace_wait_ready`,
    the post-start `workspaceUnitShow` and MainPID check, lease requests
    wrapped `workspace: folder %s: %w. One sandbox per folder: refusing a
    second one`). Harness: fake `systemd-run` plus the bridge stand-in (writes
    `NAME.ready`, opens `NAME.go` non-blocking so the go-ahead write
    succeeds). Cases: `up-name-simple` (exit 0, `container c1 is up (unit
    overlayfs-workspace-c1.service)`, record bytes in `observed["record"]`),
    `up-name-record-mixed` (git + overlay attachments and a cache socket in
    the record), `up-name-lease-refused`, `up-name-lease-partial` (first
    lease dropped on unwind), `up-name-no-mainpid`, `up-name-start-failed-log`
    (the lease reply switches the unit to failed and writes the log; the
    start failure carries `workspaceLogTail`).

12. **Unwind of a started unit and leases** — Go
    `workspace_up.go:535-558`.
    C++ status: **ported** (`workspace_unwind` stops a started unit, calls
    `reset-failed`, unleases with the up's own pid, releases created folders,
    restores/removes the record; a stop that cannot be confirmed returns
    before the rest, as Go does). Cases: `up-name-lease-partial`,
    `up-name-unwind-stop-unconfirmed` (record stays, folders are not
    released), `up-name-no-mainpid`, `up-name-start-failed-log`.

13. **Command-level and full-matrix cases** — `workspace_command.go:53-55`.
    C++ status: **ported** (the credential check was already in `main()`; the
    container route is now recorded through it). Harness: a case may wrap the
    program (`"wrap": ["unshare", "-r"]`) and `self_copy` copies the binary to
    `CASE/self/workspace` with a sibling `CASE/self/bin/bwrap`. Cases:
    `up-name-root-userns` (`unshare -r`: `workspace runs with the caller's own,
    ordinary credentials`, exit 2), `up-name-release-bwrap` (the sibling
    `bin/bwrap` is what `bwrap --check` runs; no flag, no `$BWRAP_BIN`), and
    the combined `gits` + `overlays` + `caches` success `up-name-record-mixed`.

Also closed with Go-recorded cases: the cancelled context in
`workspaceReleaseGo` / `workspaceWaitReady` (`up-name-cancel-release-go`,
`up-name-cancel-wait-ready`: the third `show` signals the calling up and
sleeps, the child is killed, `workspaceStopUnit` under the cancelled context
yields `context canceled; and the unit could not be confirmed stopped: context
canceled` as the INFO `cancelled` line, record and folders stay) and the
2000-byte log tail (`up-name-start-failed-log-long`). C++ installs the
SIGINT/SIGTERM handlers for the up command, makes `workspace_systemctl`
cancel-aware (a child running at cancellation is killed; one started after it
runs to completion and the call still returns `context canceled`), and checks
the cancellation between the wait-loop polls. Not covered: cancellation while
`bwrap --check` or `systemd-run` is running (Go's `workspaceExec` returns the
child's status rather than `ctx.Err` there).
