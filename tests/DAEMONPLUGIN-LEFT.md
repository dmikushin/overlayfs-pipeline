# DAEMONPLUGIN remaining host-only cases

## Plugin server stops after readiness

The product exposes no non-test mechanism that stops only the in-process plugin server while leaving its control daemon alive. Go's `PLUGIN_SILENT` hook simulates a server that accepts without answering during startup; it does not stop a running server. Adding a C++ test-only stop hook would violate the port rule. The code path is covered by the serving thread's completion reporting in `cpp/core/control_server.cpp`, but the real-process Go/C++ differential case remains host-only until an existing production failure mechanism is identified.

## Daemon handover retains the plugin listener and lock

`cpp/core/control_server.cpp` owns the C++ control daemon used by `wscore_control`. It does not implement Go's daemon handover path: it neither calls `ws::handover::take_inherited()` nor receives `SIGUSR2` as a handover request nor calls `ws::handover::start_successor()`.

`cpp/core/handover.cpp` already implements a separate `wscore_handover` server with the five-descriptor transfer protocol. That executable owns its own control listener, control lock, plugin listener, and plugin lock; it is not the daemon started by `wscore_control`. Consequently passing only the plugin listener and lock from `control_server.cpp` would create an incompatible second ownership model and cannot reproduce Go `daemon.go:418-424`, where one daemon transfers both listeners and both locks atomically.

The later control-daemon-handover slice must integrate the existing protocol into `wscore_control`:

1. obtain `Inherited` before binding the control or plugin sockets;
2. construct `SnapListener` from inherited plugin and lock descriptors;
3. transfer the running daemon's control listener/lock plus `SnapListener` descriptors through `start_successor` after a `SIGUSR2` request;
4. retain the plugin socket path when either daemon closes its descriptor, matching Go `SetUnlinkOnClose(false)`;
5. prove with the Go daemon and C++ daemon on one fixture that the plugin socket survives the handover and answers readiness Stat from the successor.

This is host-only because it requires a release-layout `PREFIX/current/workspaced` successor executable and a daemon-to-daemon handover. No test-only descriptor injection is permitted.
