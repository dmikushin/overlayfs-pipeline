package engine

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"testing"
)

func TestStrictMountOwnersRecorder(t *testing.T) {
	output := os.Getenv("RUNTIMEREC_RECORDER_OUTPUT")
	if output == "" {
		t.Fatal("RUNTIMEREC_RECORDER_OUTPUT is required")
	}
	root := t.TempDir()
	var recorded string
	cfg := &Config{
		Root:                  filepath.Join(root, "root"),
		State:                 filepath.Join(root, "state"),
		Projects:              filepath.Join(root, "projects"),
		ProjectPaths:          []string{root},
		RequestTimeoutSeconds: 1,
	}
	for _, body := range []string{
		"version: 1\nproject: runtime\n",
		"version: 2\nproject: runtime\n",
	} {
		file, err := os.CreateTemp(root, "project-")
		if err != nil {
			t.Fatal(err)
		}
		if _, err := file.WriteString(body); err != nil {
			t.Fatal(err)
		}
		if _, err := file.Seek(0, 0); err != nil {
			t.Fatal(err)
		}
		files := []*os.File{nil, nil, nil, file}
		project, err := strictMountOwners(cfg, files)
		if _, err := files[3].Seek(0, 0); err != nil {
			t.Fatal(err)
		}
		copied, readErr := io.ReadAll(files[3])
		files[3].Close()
		if err != nil || readErr != nil {
			t.Fatalf("strictMountOwners err=%v read=%v", err, readErr)
		}
		recorded += fmt.Sprintf("body=%q project=%q copied=%q\n", body, project, string(copied))
	}
	if err := os.WriteFile(output, []byte(recorded), 0600); err != nil {
		t.Fatal(err)
	}
}
