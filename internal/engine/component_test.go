package engine

import (
	"bytes"
	"strings"
	"testing"
)

// The `component=` field of a log line names the program that runs: R3 split the engine into
// workspaced and workspace, and the field was the constant "workspaced" for both, so a
// `workspace` command's error line claimed to come from the daemon. Every command builds its
// logger with setupLogging (ops.go); the line it writes has to carry its own program's name.
func TestLogComponentIsTheRunningProgram(t *testing.T) {
	for _, tc := range []struct{ prog, want string }{
		{ProgramWorkspace, "component=workspace "},
		{ProgramWorkspaced, "component=workspaced "},
	} {
		oldProgram, oldClient, oldLogger := program, clientStderr, logger
		var buf bytes.Buffer
		clientStderr = newAsyncWriter("the log", &buf, 16)
		program = tc.prog
		closer := setupLogging(nil, "status")
		logger.Error("request failed", "exit", exitFailure)
		closer.Close()
		clientStderr.flush()
		program, clientStderr, logger = oldProgram, oldClient, oldLogger
		line := buf.String()
		if !strings.Contains(line, tc.want) {
			t.Fatalf("an error line of %s = %q, want %q in it", tc.prog, line, tc.want)
		}
	}
}
