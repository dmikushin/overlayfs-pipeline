package engine

import (
	"strings"
	"testing"
)

// The default control socket (/run/overlayfs-pipeline/control.sock) is the live service's. A test
// build of the user's program -- what tests and agents run as `workspace` -- must refuse it
// unless BUILD_SNAPSHOTTER_CONTROL names the instance; a release keeps the default, and so does
// the daemon's own program (a test build of it is what the harness starts, and it dials the
// socket of the instance it serves). Two incidents on 2026-12-11 sent `workspace` calls to the
// live service because the variable was not set.
//
// This test is the check for both builds: `go test` builds the release variant (hooks_release.go)
// and `go test -tags testhooks` the test variant, and each asserts its own branch.
func TestDialControlRefusesLiveDefaultInTestBuild(t *testing.T) {
	old := program
	defer func() { program = old }()

	// An explicit instance always wins: both programs, both builds.
	t.Setenv(controlEnv, "/tmp/instance.sock")
	for _, prog := range []string{ProgramWorkspace, ProgramWorkspaced} {
		program = prog
		if path, err := dialControl(); err != nil || path != "/tmp/instance.sock" {
			t.Fatalf("%s with $%s set: dialControl = %q, %v; want /tmp/instance.sock", prog, controlEnv, path, err)
		}
	}

	// Unset: the daemon's own program keeps the default in every build.
	t.Setenv(controlEnv, "")
	program = ProgramWorkspaced
	if path, err := dialControl(); err != nil || path != defaultControl {
		t.Fatalf("the daemon with $%s unset: dialControl = %q, %v; want the default %s", controlEnv, path, err, defaultControl)
	}

	// Unset: the user's program -- refused by a test build, the default in a release.
	program = ProgramWorkspace
	path, err := dialControl()
	if testHooksBuilt {
		if err == nil || path != "" || !strings.Contains(err.Error(), controlEnv) || !strings.Contains(err.Error(), defaultControl) {
			t.Fatalf("test build of workspace with $%s unset: dialControl = %q, %v; want a refusal naming $%s and %s",
				controlEnv, path, err, controlEnv, defaultControl)
		}
		return
	}
	if err != nil || path != defaultControl {
		t.Fatalf("release build of workspace with $%s unset: dialControl = %q, %v; want the default %s", controlEnv, path, err, defaultControl)
	}
}
