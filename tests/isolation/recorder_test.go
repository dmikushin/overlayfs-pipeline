package engine

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

type isolationGoldenCase struct {
	Name       string          `json:"name"`
	Config     json.RawMessage `json:"config"`
	Validation string          `json:"validation"`
	Isolation  json.RawMessage `json:"isolation,omitempty"`
}

func isolationRecorderConfig(root string) Config {
	return Config{
		Root: root + "/backend", Socket: root + "/plugin/plugin.sock", State: root + "/state", View: root + "/view",
		LogFile: root + "/log/audit.jsonl", Projects: root + "/projects", Control: root + "/control/control.sock",
		ProjectPaths: []string{root + "/source"}, LogMaxBytes: 4096, LogKeep: 1, CheckpointDepth: 2,
		UserQuota: "off", MaintenanceEvery: 1, LockTimeoutSeconds: 1, LockWaitSeconds: 1,
		CleanupTimeoutSeconds: 1, MaxClients: 1, RequestTimeoutSeconds: 1, ReapIntervalSeconds: 1, SweepTimeoutSeconds: 1,
	}
}

func TestIsolationRecorder(t *testing.T) {
	golden := os.Getenv("ISOLATION_GOLDEN")
	if golden == "" { t.Fatal("ISOLATION_GOLDEN is required") }
	root := "/dev/shm/isolation-golden"
	base := isolationRecorderConfig(root)
	cases := []struct { name string; change func(*Config) }{
		{"defaults", func(*Config) {}},
		{"no-log-file", func(c *Config) { c.LogFile = "" }},
		{"no-projects", func(c *Config) { c.Projects = "" }},
		{"relative-control", func(c *Config) { c.Control = "control.sock" }},
		{"relative-root", func(c *Config) { c.Root = "relative" }},
		{"invalid-quota", func(c *Config) { c.UserQuota = "bad" }},
		{"invalid-log-limit", func(c *Config) { c.LogMaxBytes = 4095 }},
		{"invalid-project-prefix", func(c *Config) { c.ProjectPaths = []string{"relative"} }},
	}
	if err := os.MkdirAll(root+"/projects", 0700); err != nil { t.Fatal(err) }
	if err := os.WriteFile(filepath.Join(root, "projects", "other.claim"), []byte(`["/claimed/a","worktree:retired"]`), 0600); err != nil { t.Fatal(err) }
	out := make([]isolationGoldenCase, 0, len(cases))
	for _, test := range cases {
		cfg := base
		test.change(&cfg)
		encoded, err := json.Marshal(cfg)
		if err != nil { t.Fatal(err) }
		row := isolationGoldenCase{Name: test.name, Config: encoded}
		if err := cfg.validate(); err != nil { row.Validation = err.Error() } else {
			row.Validation = ""
			payload, err := json.Marshal(cfg.isolation())
			if err != nil { t.Fatal(err) }
			row.Isolation = payload
		}
		out = append(out, row)
	}
	data, err := json.MarshalIndent(out, "", "  ")
	if err != nil { t.Fatal(err) }
	if err := os.WriteFile(golden, append(data, '\n'), 0600); err != nil { t.Fatal(err) }
}
