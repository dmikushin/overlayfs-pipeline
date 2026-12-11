package engine

import (
	"context"
	"strings"
	"testing"
)

// TestWorkspaceVersion: the version spellings print the release identity
// before any command is dispatched, for both names (main.go's dispatch asks
// versionAsked before it looks at argv[0]: one binary, two names, one
// answer). printVersion writes to clientStdout, as every client-facing line
// of this binary does, so that buffer is what the test reads.
func TestWorkspaceVersion(t *testing.T) {
	saved := clientStdout
	defer func() { clientStdout = saved }()
	for _, form := range []string{"-version", "--version", "version"} {
		clientStdout = &lockedBuffer{}
		if err := dispatch(context.Background(), []string{form}); err != nil {
			t.Fatalf("%s: %v", form, err)
		}
		clientStdout.mu.Lock()
		out := clientStdout.buf.String()
		clientStdout.mu.Unlock()
		if !strings.Contains(out, "commit=") || strings.Contains(out, "unknown workspace command") {
			t.Fatalf("%s printed %q", form, out)
		}
	}
}

// TestVersionAsked: the argv forms printVersion answers, and the ones it
// leaves to the commands of either name.
func TestVersionAsked(t *testing.T) {
	for _, args := range [][]string{{"-version"}, {"--version"}, {"version"}} {
		if !versionAsked(args) {
			t.Errorf("%q: not a version question", args)
		}
	}
	for _, args := range [][]string{nil, {"ps"}, {"-h"}, {"up", "-version"}} {
		if versionAsked(args) {
			t.Errorf("%q: read as a version question", args)
		}
	}
}
