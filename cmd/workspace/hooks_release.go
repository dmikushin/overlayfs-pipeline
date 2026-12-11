//go:build !testhooks

package main

import "strings"

// The release build has no test hooks: every hook point reads "" and the
// names of the hook variables are not in the binary (TestReleaseBinaryHasNoTestHooks).
// The test harness builds with -tags testhooks (hooks_test_build.go).

const testHooksBuilt = false

func testHook(string) string { return "" }

func testHookFile(*Config, string) string { return "" }

func jobTrace(*Config, string, string) func() { return func() {} }

func jobGate(*Config, string) {}

// scrubEnv removes every variable whose name contains _TEST_ from env, so
// no test hook of a script the daemon or the worktree client runs
// (the retired worktree client's WTP_TEST_*, WT_TEST_*, OVERLAYFS_PIPELINE_TEST_*) is
// reachable through the environment of a release.
func scrubEnv(env []string) []string {
	out := env[:0:0]
	for _, kv := range env {
		name, _, _ := strings.Cut(kv, "=")
		if !strings.Contains(name, "_TEST_") {
			out = append(out, kv)
		}
	}
	return out
}

// testHookPrefix: a release has no test hooks (see hooks_test_build.go).
const testHookPrefix = ""

// testHookEnv: a release has no kill hooks; journal-points says so.
func testHookEnv(string) string { return "none-in-release" }
