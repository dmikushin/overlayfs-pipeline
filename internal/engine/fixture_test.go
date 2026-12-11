package engine

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// fixtureProjectFile is ProjectFixture.yml() of the harness: the file that
// `build-snapshotter up -f` carries to the daemon on descriptor 3
// (integration_test.py, project_yml(): version, project, path; the limits
// block is empty there). It is also the "landing:" file the harness writes to
// prove retired sections are refused, with "landing:" where "path" is: the
// changed case below makes it one, and the engine's refusal of that is
// correct.
const fixtureProjectFile = "version: 1\nproject: p\npath: DIR/warm\n"

// TestFixtureProjectFileIsAccepted: the project file the harness writes is
// accepted by parseProjectFile, the one decoder of the project file, and the
// harness's repository is what --source needs. A harness fixture the engine
// refuses makes every scenario that brings a project up fail with the
// engine's "project file: ..." error, which reads like an engine defect;
// integration_test.py:fixture_project_file_matches_the_accepted_schema runs
// this test, so the failure lands on the harness side.
func TestFixtureProjectFileIsAccepted(t *testing.T) {
	dir := t.TempDir()
	cfg := Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		Projects: filepath.Join(dir, "projects"), ProjectPaths: []string{dir}}
	cases := []struct {
		who    string
		file   string
		accept bool
	}{
		{"harness", fixtureProjectFile, true},
		{"changed", strings.Replace(fixtureProjectFile, "path", "landing", 1), false},
	}
	for _, c := range cases {
		body := strings.Replace(c.file, "DIR", filepath.Join(dir, "warm"), 1)
		spec, err := parseProjectFile(&cfg, []byte(body))
		if (err == nil) != c.accept {
			t.Errorf("%s: parseProjectFile(%q) = %v, want accepted=%v", c.who, body, err, c.accept)
		}
		if err == nil && spec.Project != "p" {
			t.Errorf("%s: project %q", c.who, spec.Project)
		}
	}
	// --source: the fixture repository must be a Git repository with a HEAD
	// commit, or `up --source .` fails before it reads the file.
	src := filepath.Join(dir, "src-p")
	for _, name := range []string{"src/a.c", "src/b.c", "BRIEF.md", "tools/pipeline-seed.sh"} {
		if err := os.MkdirAll(filepath.Dir(filepath.Join(src, name)), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(src, name), []byte("f\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	git := func(args ...string) {
		t.Helper()
		cmd := exec.Command("git", append([]string{"-C", src}, args...)...)
		cmd.Env = append(os.Environ(), "GIT_AUTHOR_NAME=t", "GIT_AUTHOR_EMAIL=t@t", "GIT_COMMITTER_NAME=t", "GIT_COMMITTER_EMAIL=t@t")
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v: %s", args, err, out)
		}
	}
	git("init", "-q", "-b", "main")
	git("add", "-A")
	git("commit", "-qm", "base")
}
