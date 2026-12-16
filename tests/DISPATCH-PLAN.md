# Go dispatch contract and C++ convergence plan

## Reference

`internal/engine/main.go:214-570` is the complete `workspaced` dispatch. The
Go caller `Main` installs the package logger before `dispatch`; therefore an
error before `setupLogging` is emitted by that package logger. This document
uses **banner** for the request line emitted by `setupLogging`, and **gate**
for `checkStateFormat` at `main.go:390-404`.

The target is one C++ dispatch function. Both the direct executable path and a
request child must enter it after preserving their input command and arguments.
That function parses the command FlagSet before configuration is loaded, loads
configuration, establishes the command logging identity/banner, runs the single
state-format gate, then calls the command body. `daemon` and `check-state` load
configuration and establish logging but intentionally skip the shared gate.

## Go order by command

| Go command(s) | Flag parse | banner/logging | config load | format gate | command body |
|---|---|---|---|---|---|
| `-version`, `version`, `--version` | none | none | none | none | `printVersion` |
| empty, `-h`, `--help`, `help` | none | none | none | none | `usageText` |
| `journal-points`, `folder-mount`, `folder-job`, `mount-worker`, `mount-worker-wait`, `fork-mount-helper`, `build-exec-gate`, `request-supervisor`, `fs-read`, `audit-append` | command-specific direct arguments; no shared `FlagSet` | none | none | none | respective direct helper |
| `init` | `initPipeline` parses its own FlagSet | none | none | no shared gate; `initPipeline` performs migration | `initPipeline` |
| `check-quota-mount` | its own arguments | none | none | none | `checkQuotaMount` |
| `handover` | its own arguments | `setupLogging(nil, "handover")` before its body | none | none | `handoverCommand` |
| `agent` | `agentClient` owns its flags | `setupLogging(nil, "agent")` before its body | none | none | `agentClient` |
| `folder` | `folderCommand` parses and owns its flags | `folderCommand` loads config then `setupLogging(cfg, "folder")` | inside `folderCommand`, after its parse | inside `folderCommand`, after logging | `folderCommand` |
| `daemon`, `check-state` | main FlagSet: `-config` | after config load | `loadConfig` | skipped | `daemon`, `printCheckState` |
| `status`, `ps`, `list`, `head`, `config`, `logs`, `explain` | main FlagSet, including their documented flags | after bounded config load; read-only commands use discard logger except full-argv disclosure | `loadConfigBounded` | once after logging; bounded reader | respective body/helper |
| `serve`, `generation`, `project`, `up`, `down`, `restore-runtime`, `pause`, `resume`, `pin`, `run`, `sweep`, `remove`, `archive`, `restore` | main FlagSet with each command's documented flags | after config load | `loadConfig` | once after logging | respective body |
| unknown command | no FlagSet is built | none | none | none | usage + `usageError` |
| client command without service config | no FlagSet is built | only legacy `ps`, `down`, `logs` call `setupLogging(nil, command)` | none | none | client routing/refusal |

`main.go:421-424` checks unexpected positional words *after* the gate. Bodies
that own positionals (`run`, `sweep`, `remove`, `archive`, `restore`, `pin`,
`logs`, `explain`) receive the FlagSet remainder after the gate.

## Current C++ locations

| Step | Current direct/operator path | Current request path |
|---|---|---|
| executable routing | `cpp/control_main.cpp:32-96` | `control_main.cpp:38-60` builds `--request`; `commands.cpp:3823 request_main` |
| parse | private `commands_ops.cpp:233 FlagSet`, separately in each `run_*` | `commands.cpp:3364 parse_flags`, then many command-specific parses |
| config load | `commands_ops.cpp:695 load_command_config`, called per runner | `commands.cpp:3900-3917 load_config` |
| logging/banner | `commands_ops.cpp:483 Session`; no shared setup phase | `commands.cpp:3934-3942` writes the request banner |
| state-format gate | `commands_ops.cpp:578 check_state_format`, called separately by pause/resume, project and generation | absent in `request_main` before command routing; command-specific readers can impose their own checks |
| command bodies | `run_pause_resume`, `run_project`, `run_generation`, `run_check_state`, `run_init`, `run_journal_points` | `cmd_status`, `cmd_ps`, `cmd_list`, `cmd_head`, `cmd_config`, `cmd_logs`, `cmd_explain`, `cmd_pin`, `cmd_remove`, `cmd_sweep`, request up/down |

The direct path violates Go ordering because every runner owns configuration and
state checks. The request child violates it because it has a second preflight
with a different command list. In particular the former loaded config before
reporting `pause -bad`, while Go returns the FlagSet refusal first.

## Change sequence

1. Give `commands` a public `dispatch_main(argc, argv)` and route both direct
   invocation and `--request` through it. Preserve only server/bootstrap modes
   in `control_main.cpp`.
2. Make `dispatch_main` select a command specification holding Go's FlagSet
   names, boolean flags and usage. It calls shared `parse_flags` exactly once
   before loading configuration. A parse failure returns its Go usage/error
   before a config read or request banner.
3. Centralize load, logging/banner and state-format checking in that dispatcher.
   Keep the gate as one call site so FSREAD can later substitute a bounded
   reader without changing any command body. `daemon` and `check-state` are the
   only commands that skip it, matching Go.
4. Convert operator runners to bodies receiving parsed flags and a loaded
   `EngineConfig`; delete their format gates and their duplicate config loads.
5. Record the Go matrix described in the task, normalize only time, pid,
   request and invocation fields, and assert C++ stdout, stderr and exit status
   equal the recording for every covered command/case.
