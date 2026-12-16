# Control-daemon release handover plan

Scope: move the existing C++ handover protocol from the standalone `wscore_handover`
server into `wscore_control`'s `daemon`/control-server path. The Go daemon is the
reference; this document records the source steps before the move.

| # | Go reference | Go step | C++ status at `8afee1ee` | C++ destination |
|---|---|---|---|---|
| 1 | `internal/engine/daemon.go:256-285`, `handover.go:70-108` | Route `SIGUSR2`, detect `OVERLAYFS_PIPELINE_HANDOVER`, remove it from descendants, adopt fds 3--7, keep socket paths on close. | Protocol helper exists in `cpp/core/handover.cpp:586-635`; `wscore_control` never calls it. | `cpp/core/control_server.cpp::serve` before instance lock/bind; expose only daemon-owned state through `control_server.hpp`. |
| 2 | `internal/engine/daemon.go:287-359` | Reuse inherited control lock/listener/plugin lock/listener, otherwise lock then bind fresh control socket. | Separate server does this in `cpp/core/handover.cpp:946-1015`; production server always opens/locks/binds fresh in `cpp/core/control_server.cpp:1358-1516`. | `cpp/core/control_server.cpp::serve`; plugin ownership must use DAEMONPLUGIN's `PluginRun` lifecycle. |
| 3 | `internal/engine/daemon.go:364-405`, `handover.go:110-160` | Start normally; after first successful start write pid, notify `READY=1`, and for a successor notify `MAINPID=<pid>\nREADY=1` then wait for `BARRIER=1`. Then report `ready\n` to predecessor. | `sd_notify` and `report_ready` exist in `cpp/core/handover.cpp:645-713`, but the production start success path has neither. | `cpp/core/control_server.cpp` at first successful start / `PluginRun` ready boundary, using helper from `handover.cpp`. |
| 4 | `internal/engine/daemon.go:408-460`, `handover.go:173-253` | On `SIGUSR2`, require live plugin listener, validate the release, duplicate both listeners and locks, exec the same absolute argv with fds 3--7, and retain the old daemon if readiness fails. | `start_successor` exists in `cpp/core/handover.cpp:715-873`; only standalone `handover::serve` invokes it. | `cpp/core/control_server.cpp` handover worker; `control_main.cpp` passes original daemon argv into `ServerOptions`. |
| 5 | `internal/engine/daemon.go:425-448`, `handover.go:162-171` | Atomically write `CONTROL.handover` before closing the old control listener; failure restores `CONTROL.pid`. | `Record` / `write_record` exist in `cpp/core/handover.cpp:566-584`; standalone server writes it. | `cpp/core/control_server.cpp` handover completion. |
| 6 | `internal/engine/daemon.go:462-578` | One goroutine owns each accepted connection; after a successful handover close only the predecessor listener, wait for all live request goroutines, then stop plugin/background work and exit. | Standalone test server has one fd-owning thread per connection and live-counter drain in `cpp/core/handover.cpp:1034-1228`; production server uses a thread vector but no handover drain. | `cpp/core/control_server.cpp`; retain its request semantics and make drain wait for its live counter before stopping DAEMONPLUGIN's `PluginRun`. |
| 7 | `internal/engine/handover.go:256-345`, `cmd/workspace/main.go:259-277` | `workspaced handover PREFIX` is an operator command that scans pid records and sends `SIGUSR2`; Go has no separate handover daemon binary. | C++ builds a separate `wscore_handover` in `cpp/CMakeLists.txt:213-214`, with `cpp/handover_main.cpp`; it is a temporary surrogate, not a Go counterpart. | Fold required helper calls into `wscore_control`; delete `handover_main.cpp` target and its test-only executable wiring after production tests exercise the daemon path. The operator command is outside this slice unless already owned by dispatch. |

## Required observations and acceptance cases

The expected values are to be recorded by running an isolated Go daemon first, then
an isolated C++ daemon with equivalent activation. Neither run may use
`/run/overlayfs-pipeline/control.sock` or a real systemd notify socket.

1. **Inherited descriptors**: successor receives control listener + lock and plugin
   listener + lock on fds 3, 4, 5, 6, and readiness pipe on fd 7; handover env is
   absent from request descendants.
2. **No request cut**: a request accepted before and one during successor readiness
   receive their normal replies; after readiness, the successor serves new requests.
3. **Notify order**: fresh daemon sends `READY=1`; successor sends
   `MAINPID=<successor pid>\nREADY=1`, then `BARRIER=1` carrying a pipe fd, and does
   not release predecessor until the barrier peer closes that fd.
4. **Record and logs**: handover record precedes predecessor listener close and says
   `handed over`; logs include request, transfer, last-request completion. A failed
   successor produces `failed: CAUSE`, restores pid record, and predecessor serves.
5. **Host-only cases**: real systemd manager ownership / `MAINPID` effect and real
   release layout activation are host-only because tests use a private notify socket
   and test release directory, not the service manager or installed release.

The changed C++ cases must fail when inherited adoption, handover drain, or barrier
ordering is removed. Targeted gates are the two sequential configurations of:

```
cpp/run-tests.sh -R 'Handover|Daemon|Notify|ControlServer|Serve|Plugin'
```
