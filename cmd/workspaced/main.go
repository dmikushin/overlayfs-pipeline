package main

// workspaced is the service's program: the daemon and every service-side and
// internal command (the unit's ExecStart, the jobs a folder runs, the helpers
// the engine re-executes). See internal/engine.

import "build-snapshotter/internal/engine"

func main() { engine.Main(engine.ProgramWorkspaced) }
