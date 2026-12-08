//go:build !testhooks

package main

import (
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"testing"
)

// The release build (what install.sh builds: no tags) carries no test hook:
// none of the hook variable names is in the binary, and -version says so.
func TestReleaseBinaryHasNoTestHooks(t *testing.T) {
	bin := filepath.Join(t.TempDir(), "build-snapshotter")
	build := exec.Command("go", "build", "-trimpath", "-o", bin, "build-snapshotter/cmd/build-snapshotter")
	if out, err := build.CombinedOutput(); err != nil {
		t.Fatalf("release build failed: %v\n%s", err, out)
	}
	out, err := exec.Command("strings", "-a", bin).Output()
	if err != nil {
		t.Fatalf("strings %s: %v", bin, err)
	}
	for _, line := range strings.Split(string(out), "\n") {
		for _, name := range []string{"BUILD_SNAPSHOTTER_TEST_", "OVERLAYFS_PIPELINE_TEST_"} {
			if strings.Contains(line, name) {
				t.Errorf("release binary contains test hook name %q in %q", name, line)
			}
		}
	}
	version, err := exec.Command(bin, "-version").Output()
	if err != nil || !strings.Contains(string(version), "testhooks=off") {
		t.Errorf("release -version = %q (%v), want testhooks=off", version, err)
	}
}

// A release strips every *_TEST_* variable from the environment of what the
// daemon and the worktree client run.
func TestScrubEnvStripsTestVariables(t *testing.T) {
	env := []string{"PATH=/usr/bin", "OVERLAYFS_PIPELINE_TEST_FREE_BYTES=0", "WTP_TEST_FAULT=skip-whiteout",
		"WT_TEST_KILL_AT=parking", "BUILD_SNAPSHOTTER_TEST_PAUSE=x:y", "HOME=/h", "MY_TESTVAR=1"}
	got := scrubEnv(env)
	want := []string{"PATH=/usr/bin", "HOME=/h", "MY_TESTVAR=1"}
	if !slices.Equal(got, want) {
		t.Fatalf("scrubEnv = %q, want %q", got, want)
	}
	if env[1] != "OVERLAYFS_PIPELINE_TEST_FREE_BYTES=0" {
		t.Fatalf("scrubEnv modified its input: %q", env)
	}
}
