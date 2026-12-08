//go:build testhooks

package main

import (
	"os"
	"path/filepath"
	"strings"
)

// The test harness's build (go build -tags testhooks): hook points read
// BUILD_SNAPSHOTTER_TEST_<NAME> from the environment, and file hooks from
// test-hooks/<NAME> next to the config, which only the harness writes into
// its disposable config directory. Never installed (install.sh builds
// without the tag).

const testHooksBuilt = true

func testHook(name string) string { return os.Getenv("BUILD_SNAPSHOTTER_TEST_" + name) }

func testHookFile(cfg *Config, name string) string {
	data, err := os.ReadFile(filepath.Join(filepath.Dir(cfg.path), "test-hooks", name))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(data))
}

// scrubEnv keeps the environment: the harness drives worktree.py's hooks
// through it.
func scrubEnv(env []string) []string { return env }
