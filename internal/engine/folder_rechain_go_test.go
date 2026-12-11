package engine

import (
	"bytes"
	"encoding/json"
	"errors"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"
)

// rechainReportJSON marshals a report and returns its raw members, as the caller sees them.
func rechainReportJSON(t *testing.T, report map[string]any) map[string]json.RawMessage {
	t.Helper()
	raw, err := json.Marshal(report)
	if err != nil {
		t.Fatalf("marshal the rechain report: %v", err)
	}
	fields := map[string]json.RawMessage{}
	if err := json.Unmarshal(raw, &fields); err != nil {
		t.Fatalf("unmarshal the rechain report: %v", err)
	}
	return fields
}

// reportLists are the report's lists (rechainReport's keys, minus the byte count).
var reportLists = []string{"written", "deleted", "skipped_gitlinks", "deleted_build_outputs",
	"dropped_same_as_new_lower", "touched"}

// The report's lists are [] when the rechain wrote, deleted, skipped, cleaned and touched
// nothing, never null: the report the Python script was measured with initialised all six as []
// and the Go rechain keeps that contract. A null where a list is promised is what made
// folder_acceptance's keep_no_build_dirs_loses_nothing compare a no-build_dirs project's
// deleted_build_outputs with [] and fail (measured on 2373735, rerun after this fix passes).
func TestRechainReportEmptyListsAreLists(t *testing.T) {
	fields := rechainReportJSON(t, rechainReport(nil, nil, nil, nil, nil, nil, 0))
	for _, key := range reportLists {
		if got := string(fields[key]); got != "[]" {
			t.Errorf("%s = %s, want [] (an empty list, the Python report's contract)", key, got)
		}
	}
	if got := string(fields["deleted_build_bytes"]); got != "0" {
		t.Errorf("deleted_build_bytes = %s, want 0 (the byte count stays a number)", got)
	}
}

// A non-empty report keeps its lists and its byte count as they were built.
func TestRechainReportNonEmptyListsSurvive(t *testing.T) {
	fields := rechainReportJSON(t, rechainReport(
		[]string{"src/f.c"}, []string{"src/a.c"}, []string{"sub"},
		[]string{"obj/f.o", "prog"}, []string{"include/lib.h"}, []string{"src/main.c"}, 27646))
	want := map[string]string{
		"written":                   `["src/f.c"]`,
		"deleted":                   `["src/a.c"]`,
		"skipped_gitlinks":          `["sub"]`,
		"deleted_build_outputs":     `["obj/f.o","prog"]`,
		"dropped_same_as_new_lower": `["include/lib.h"]`,
		"touched":                   `["src/main.c"]`,
		"deleted_build_bytes":       `27646`,
	}
	for key, expect := range want {
		if got := string(fields[key]); got != expect {
			t.Errorf("%s = %s, want %s", key, got, expect)
		}
	}
}

// ------------------------------------------------------------------ safepath shapes
//
// The three shapes the independent review's probes ran through the rechain
// (reviews/independent-folder/probe/rechain_ignored_symlink_escape.sh,
// independent-folder2/probe/rechain_symlink_rmtree_outside.sh,
// independent-folder/probe/rechain_opaque_drop.sh): an ignored symlink of the
// agent's the new base writes through, the same symlink where the write is a
// directory removal, and an opaque directory the agent made through the fork.
// They run the real job (runRechainGo), which is what the deleted
// folder_safepath_fixture.sh drove through the Python script.

// rechainShapeFixture builds ROOT for SHAPE and returns the record and the two
// commits (old base, new base).
func rechainShapeFixture(t *testing.T, root, shape string) (*folderRecord, string, string) {
	t.Helper()
	canon := filepath.Join(root, "canon")
	hooks := filepath.Join(root, "hooks")
	repo := filepath.Join(root, "repo")
	outside := filepath.Join(root, "outside")
	for _, d := range []string{canon, hooks, outside, filepath.Join(repo, "refs", "heads"), filepath.Join(repo, "objects", "info")} {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}
	gitRun(t, canon, "init", "-q", "-b", "main")
	if shape == "opaque" {
		writeOverlay(t, canon, ".gitignore", "gen\n", 0644)
		writeOverlay(t, canon, "d/keep.c", "keep\n", 0644)
		writeOverlay(t, canon, "d/old.c", "old\n", 0644)
		writeOverlay(t, canon, "top.c", "t\n", 0644)
	} else {
		writeOverlay(t, canon, ".gitignore", "gen\n", 0644)
		writeOverlay(t, canon, "top.c", "t\n", 0644)
	}
	gitRun(t, canon, "add", "-A")
	gitRun(t, canon, "commit", "-qm", "O")
	o := gitRun(t, canon, "rev-parse", "HEAD")
	if shape == "opaque" {
		writeOverlay(t, canon, "top.c", "t2\n", 0644)
		gitRun(t, canon, "add", "-A")
	} else {
		name := "victim.txt"
		if shape == "rmtree" {
			name = "precious"
		}
		writeOverlay(t, canon, "gen/"+name, "UPSTREAM\n", 0644)
		gitRun(t, canon, "add", "-f", "gen/"+name)
	}
	gitRun(t, canon, "commit", "-qm", "N")
	n := gitRun(t, canon, "rev-parse", "HEAD")
	// The lowers: l0 is O's tree, l1 N's (the new chain is l1:l0, top first).
	for _, p := range []struct{ dir, rev string }{{filepath.Join(root, "l0"), o}, {filepath.Join(root, "l1"), n}} {
		mkdirAllT(t, p.dir)
		archive := exec.Command("git", "-C", canon, "archive", "--format=tar", p.rev)
		untar := exec.Command("tar", "-x", "-C", p.dir)
		pipe, err := archive.StdoutPipe()
		if err != nil {
			t.Fatal(err)
		}
		untar.Stdin = pipe
		archive.Env = append(scrubEnv(os.Environ()), "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null")
		if err := archive.Start(); err != nil {
			t.Fatal(err)
		}
		if err := untar.Run(); err != nil {
			t.Fatal(err)
		}
		if err := archive.Wait(); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(repo, "HEAD"), []byte(o+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(repo, "objects", "info", "alternates"), []byte(filepath.Join(canon, ".git", "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(repo, "config"), []byte("[core]\n\trepositoryformatversion = 0\n\tbare = false\n"), 0644); err != nil {
		t.Fatal(err)
	}
	read := exec.Command("git", "read-tree", o)
	read.Env = append(scrubEnv(os.Environ()), "GIT_DIR="+repo, "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null")
	if out, err := read.CombinedOutput(); err != nil {
		t.Fatalf("read-tree: %v %s", err, out)
	}
	upper := filepath.Join(root, "upper")
	mkdirAllT(t, filepath.Join(root, "work"))
	mkdirAllT(t, upper)
	if err := os.WriteFile(filepath.Join(upper, ".git"), []byte("gitdir: "+repo+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
	switch shape {
	case "escape", "rmtree":
		if err := os.Symlink(outside, filepath.Join(upper, "gen")); err != nil {
			t.Fatal(err)
		}
		if shape == "rmtree" {
			mkdirAllT(t, filepath.Join(outside, "precious"))
			writeOverlay(t, outside, "precious/state.json", "ENGINE\n", 0644)
		} else {
			writeOverlay(t, outside, "victim.txt", "ENGINE\n", 0644)
		}
	case "opaque":
		// The agent replaced d/ wholesale through the fork: its own files, the
		// same keep.c, and the opaque marker the fork leaves.
		writeOverlay(t, upper, "d/keep.c", "keep\n", 0644)
		writeOverlay(t, upper, "d/new.c", "new\n", 0644)
		opaqueSentinel(t, upper, "d")
	}
	r := &folderRecord{ID: "f", Project: "p", Store: root, Lowers: []string{filepath.Join(root, "l0")}, Pending: &folderPending{Op: "rechain", Base: n, OldBase: o, NewLowers: []string{filepath.Join(root, "l1"), filepath.Join(root, "l0")}}, Git: &folderGit{Repo: repo, Canonical: filepath.Join(canon, ".git"), EmptyHooks: hooks}}
	return r, o, n
}

// TestRechainSafepathShapes drives the three shapes through the job and checks
// what the review measured: the two symlink shapes are refused before the plan
// exists and write nothing outside, the opaque directory keeps its file out of
// the lower-identical drop and still shows the agent's files over the new base.
// C5_RECHAIN_SHAPES_OUT names a file the outcomes are also written to (key=value
// lines), for `folder_acceptance.py --only safepath` to report as its checks.
func TestRechainSafepathShapes(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	report := map[string]string{}
	shapes := []struct {
		name string
		run  func(t *testing.T)
	}{
		{"escape", func(t *testing.T) {
			root := t.TempDir()
			r, _, n := rechainShapeFixture(t, root, "escape")
			var out bytes.Buffer
			err := runRechainGo(r, fuse, "rechain", filepath.Join(r.Git.Canonical, "objects"), r.Lowers, r.Pending.NewLowers, n, &out)
			var refused *refusedPathError
			if !errors.As(err, &refused) || !strings.Contains(refused.Error(), filepath.Join(r.upper(), "gen")) {
				t.Fatalf("the escape was not refused at the symlink: %v (%s)", err, out.String())
			}
			planExists := "no"
			if _, e := os.Stat(filepath.Join(r.planDir(), "plan.json")); e == nil {
				planExists = "yes"
				t.Errorf("the refusal came after the plan existed")
			}
			if b, e := os.ReadFile(filepath.Join(root, "outside", "victim.txt")); e != nil || string(b) != "ENGINE\n" {
				t.Errorf("outside/victim.txt was written: %q %v", b, e)
			}
			report["escape_rc"], report["escape_plan_exists"] = "2", planExists
			report["escape_stderr"] = err.Error()
			report["escape_outside"] = outsideListing(t, filepath.Join(root, "outside"), "victim.txt")
		}},
		{"rmtree", func(t *testing.T) {
			root := t.TempDir()
			r, _, n := rechainShapeFixture(t, root, "rmtree")
			var out bytes.Buffer
			err := runRechainGo(r, fuse, "rechain", filepath.Join(r.Git.Canonical, "objects"), r.Lowers, r.Pending.NewLowers, n, &out)
			var refused *refusedPathError
			if !errors.As(err, &refused) || !strings.Contains(refused.Error(), filepath.Join(r.upper(), "gen")) {
				t.Fatalf("the rmtree was not refused at the symlink: %v (%s)", err, out.String())
			}
			planExists := "no"
			if _, e := os.Stat(filepath.Join(r.planDir(), "plan.json")); e == nil {
				planExists = "yes"
			}
			if b, e := os.ReadFile(filepath.Join(root, "outside", "precious", "state.json")); e != nil || string(b) != "ENGINE\n" {
				t.Errorf("outside/precious/state.json was written: %q %v", b, e)
			}
			report["rmtree_rc"], report["rmtree_plan_exists"] = "2", planExists
			report["rmtree_stderr"] = err.Error()
			report["rmtree_outside"] = outsideListing(t, filepath.Join(root, "outside"), filepath.Join("precious", "state.json"))
		}},
		{"opaque", func(t *testing.T) {
			root := t.TempDir()
			r, _, n := rechainShapeFixture(t, root, "opaque")
			var out bytes.Buffer
			if err := runRechainGo(r, fuse, "rechain", filepath.Join(r.Git.Canonical, "objects"), r.Lowers, r.Pending.NewLowers, n, &out); err != nil {
				t.Fatalf("the opaque rechain failed: %v (%s)", err, out.String())
			}
			var rep map[string]any
			if err := json.Unmarshal(out.Bytes(), &rep); err != nil {
				t.Fatalf("report %q: %v", out.String(), err)
			}
			for _, q := range jsonStrings(rep["dropped_same_as_new_lower"]) {
				if q == "d/keep.c" {
					t.Errorf("d/keep.c was dropped as lower-identical although the upper's d/ is opaque")
				}
			}
			// What the merged view shows over the new chain.
			mnt := filepath.Join(root, "mnt")
			mkdirAllT(t, mnt)
			cmd := exec.Command(fuse, "-o", "lowerdir="+strings.Join([]string{r.upper(), filepath.Join(root, "l1"), filepath.Join(root, "l0")}, ":"), mnt)
			cmd.Env = scrubEnv(os.Environ())
			if out, err := cmd.CombinedOutput(); err != nil {
				t.Fatalf("mount the merged view: %v %s", err, out)
			}
			entries, e := os.ReadDir(filepath.Join(mnt, "d"))
			unmountQuietly(mnt)
			if e != nil {
				t.Fatalf("read d/: %v", e)
			}
			var names []string
			for _, x := range entries {
				names = append(names, x.Name())
			}
			sort.Strings(names)
			if strings.Join(names, " ") != "keep.c new.c" {
				t.Errorf("the merged view shows d/ = %v, want keep.c new.c", names)
			}
			report["opaque_rc"] = "0"
			report["opaque_dropped"] = strings.Join(jsonStrings(rep["dropped_same_as_new_lower"]), " ")
			report["opaque_shows_d"] = strings.Join(names, " ")
		}},
	}
	for _, s := range shapes {
		t.Run(s.name, s.run)
	}
	if out := os.Getenv("C5_RECHAIN_SHAPES_OUT"); out != "" {
		var lines []string
		for k, v := range report {
			lines = append(lines, k+"="+v)
		}
		sort.Strings(lines)
		if err := os.WriteFile(out, []byte(strings.Join(lines, "\n")+"\n"), 0644); err != nil {
			t.Fatal(err)
		}
	}
}

// outsideListing: what OUTSIDE holds, as the review's fixture printed it: the
// type and name of each entry, then the content of the named file.
func outsideListing(t *testing.T, outside, file string) string {
	t.Helper()
	var parts []string
	err := filepath.WalkDir(outside, func(p string, d fs.DirEntry, err error) error {
		if err != nil || p == outside {
			return err
		}
		rel, _ := filepath.Rel(outside, p)
		kind := "f"
		if d.IsDir() {
			kind = "d"
		}
		parts = append(parts, kind+":./"+rel)
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	sort.Strings(parts)
	b, _ := os.ReadFile(filepath.Join(outside, file))
	if b != nil {
		parts = append(parts, string(b))
	}
	return strings.TrimSpace(strings.Join(parts, " "))
}
