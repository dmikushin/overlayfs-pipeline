//go:build recorder

package engine

import (
	"encoding/json"
	"fmt"
	"os"
	"testing"
)

type isolationGoldenCase struct {
	Name       string          `json:"name"`
	Config     json.RawMessage `json:"config"`
	Validation string          `json:"validation"`
	Isolation  json.RawMessage `json:"isolation,omitempty"`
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
		var cfg Config
		if err := json.Unmarshal(cases[i].Config, &cfg); err != nil {
			t.Fatalf("%s: %v", cases[i].Name, err)
		}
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
