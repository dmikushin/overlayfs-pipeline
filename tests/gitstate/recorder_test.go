package engine

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

// TestFolderShadowJobRecordDifferential records the Go oracle from fixtures
// constructed by tests/gitstate/build_fixtures.py.  The caller supplies the
// fixture root because the same root is subsequently consumed by C++.
func TestFolderShadowJobRecordDifferential(t *testing.T) {
	root := os.Getenv("GITSTATE_FIXTURE_ROOT")
	if root == "" {
		t.Fatal("GITSTATE_FIXTURE_ROOT is required")
	}
	fov := testFuseOverlayfs(t)
	for _, name := range []string{"clean", "dirty-index", "dirty-worktree", "untracked", "ignored", "stash", "notes", "submodule", "cap-exceeded", "hidden-index-edit", "own-work", "stash-work", "notes-work", "submodule-dirty"} {
		t.Run(name, func(t *testing.T) {
			d := filepath.Join(root, name)
			data, err := os.ReadFile(filepath.Join(d, "folderRecord.json"))
			if err != nil { t.Fatal(err) }
			var r folderRecord
			if err := json.Unmarshal(data, &r); err != nil { t.Fatal(err) }
			// The job unmounts lazily and its daemon ends later than the job: TestMain fails a run that leaves one.
			testOwnFuse(t, d)
			oldOut := os.Stdout
			read, write, err := os.Pipe()
			if err != nil { t.Fatal(err) }
			os.Stdout = write
			err = folderShadowJob(&r, fov)
			os.Stdout = oldOut
			write.Close()
			var report bytes.Buffer
			if _, copyErr := report.ReadFrom(read); copyErr != nil { t.Fatal(copyErr) }
			read.Close()
			if err != nil { t.Fatalf("folderShadowJob: %v", err) }
			if err := os.WriteFile(filepath.Join(d, "go-report.json"), report.Bytes(), 0600); err != nil { t.Fatal(err) }
		})
	}
}
