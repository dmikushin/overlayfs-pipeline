//go:build !testhooks

package engine

import "strings"

// The release build has no test hooks: every hook point reads "" and the
// names of the hook variables are not in the binary (TestReleaseBinaryHasNoTestHooks).
// The test harness builds with -tags testhooks (hooks_test_build.go).

const testHooksBuilt = false

func testHook(string) string { return "" }

func testHookFile(*Config, string) string { return "" }

func jobTrace(*Config, string, string) func() { return func() {} }

func jobGate(*Config, string) {}

// scrubEnv removes every variable whose name contains _TEST_ from env: a
// release carries no test hook, so nothing a script or a build it runs could
// set under such a name reaches it through the environment.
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
