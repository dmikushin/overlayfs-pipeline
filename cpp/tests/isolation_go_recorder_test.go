//go:build recorder

package engine

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

type isolationGoldenCase struct {
	Name       string            `json:"name"`
	Config     json.RawMessage   `json:"config"`
	Validation string            `json:"validation"`
	Isolation  json.RawMessage   `json:"isolation,omitempty"`
	Env        map[string]string `json:"env,omitempty"`
	Claims     map[string]string `json:"claims,omitempty"`
}

var isolationEnvVars = []string{"OVERLAY_LAND_PROJECT", "OVERLAY_LAND_PATH", "OVERLAY_LAND_REPO", "OVERLAY_LAND_MODULES", "OVERLAY_LAND_TAR"}

// writeClaims sets cfg.Projects to exactly the case's claim files: every other
// *.claim is removed so one case cannot leak into the next.
func writeClaims(t *testing.T, projects string, claims map[string]string) {
	if projects == "" {
		if len(claims) != 0 {
			t.Fatal("claims given for a config with no projects directory")
		}
		return
	}
	if err := os.MkdirAll(projects, 0700); err != nil {
		t.Fatal(err)
	}
	stale, err := filepath.Glob(filepath.Join(projects, "*.claim"))
	if err != nil {
		t.Fatal(err)
	}
	for _, file := range stale {
		if err := os.Remove(file); err != nil {
			t.Fatal(err)
		}
	}
	for name, body := range claims {
		if err := os.WriteFile(filepath.Join(projects, name), []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
	}
}

type isolationDecodeCase struct {
	Name  string `json:"name"`
	Input string `json:"input"`
	Error string `json:"error"`
}

func TestIsolationGoRecorder(t *testing.T) {
	path := os.Getenv("ISOLATION_GO_GOLDEN")
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var cases []isolationGoldenCase
	if err := json.Unmarshal(data, &cases); err != nil {
		t.Fatal(err)
	}
	for i := range cases {
		for _, key := range isolationEnvVars {
			t.Setenv(key, cases[i].Env[key])
		}
		var cfg Config
		if err := json.Unmarshal(cases[i].Config, &cfg); err != nil {
			t.Fatalf("%s: %v", cases[i].Name, err)
		}
		writeClaims(t, cfg.Projects, cases[i].Claims)
		if err := cfg.validate(); err != nil {
			cases[i].Validation = err.Error()
			cases[i].Isolation = nil
			continue
		}
		payload, err := json.Marshal(cfg.isolation())
		if err != nil {
			t.Fatalf("%s: %v", cases[i].Name, err)
		}
		cases[i].Validation = ""
		cases[i].Isolation = payload
	}
	encoded, err := json.MarshalIndent(cases, "", "  ")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, append(encoded, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	fmt.Printf("ISOLATION-GOLDEN %s\n", path)

	rows := []isolationDecodeCase{
		{Name: "wrong-network", Input: `{"covers":[],"exposes":null,"network":"no","forbidden":[],"minimal_root":false}`},
		{Name: "number-network", Input: `{"network":1}`},
		{Name: "partial-object", Input: `{"covers":`},
		{Name: "syntax", Input: `xyz`},
		{Name: "top-array", Input: `[1]`},
		{Name: "wrong-covers", Input: `{"covers":"a"}`},
		{Name: "cover-dir-number", Input: `{"covers":[{"dir":5}]}`},
		{Name: "wrong-minimal-root", Input: `{"minimal_root":"x"}`},
		{Name: "expose-number", Input: `{"exposes":[1]}`},
	}
	for i := range rows {
		var iso *isolation
		if err := json.Unmarshal([]byte(rows[i].Input), &iso); err != nil {
			rows[i].Error = err.Error()
		}
	}
	encoded, err = json.MarshalIndent(rows, "", "  ")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(os.Getenv("ISOLATION_GO_ERRORS"), append(encoded, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	fmt.Printf("ISOLATION-ERRORS %s\n", os.Getenv("ISOLATION_GO_ERRORS"))
}
