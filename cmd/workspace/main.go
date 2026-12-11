package main

// workspace is the user's program: the commands a user and an operator run as
// themselves, sent to the daemon over its control socket, and the hidden
// per-container unit process. See internal/engine.

import "build-snapshotter/internal/engine"

func main() { engine.Main(engine.ProgramWorkspace) }
