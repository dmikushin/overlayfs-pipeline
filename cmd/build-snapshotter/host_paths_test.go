package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"unicode/utf8"
)

// hostPathPatterns are the spellings of one host's scratch directory that a
// tracked file must not carry in code: the scripts take the scratch root from
// $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch (tests/scratch_paths.py
// for Python, tests/scratch_root.sh for shell), so a checkout works from any
// directory. A comment may still name the host where a measurement was taken.
// Assembled at run time so that this file does not match itself.
var hostPathPatterns = []string{"~" + "/scr", accountScratch()}

func accountScratch() string { return "/home/" + "marcusmae/" + "scratch" }

// uncommented drops the comments of one line of shell, Python or Go: a whole
// line whose first non-blank character starts a comment (#, //, --, ;), and a
// trailing // or # outside single quotes. Text inside quotes is code.
func uncommented(line string) string {
	trimmed := strings.TrimLeft(line, " \t")
	for _, marker := range []string{"#", "//", "--", ";"} {
		if strings.HasPrefix(trimmed, marker) {
			return ""
		}
	}
	quoted := false
	for i := 0; i < len(line); i++ {
		switch {
		case line[i] == '\'':
			quoted = !quoted
		case !quoted && strings.HasPrefix(line[i:], "//"):
			return line[:i]
		case !quoted && line[i] == '#' && (i == 0 || strings.ContainsRune(" \t", rune(line[i-1]))):
			return line[:i]
		}
	}
	return line
}

// hostPathHits lists "file:line: text" of every host scratch path in the code
// of a tracked file at HEAD (a submodule's files are not the repository's).
func hostPathHits(checkout string) ([]string, error) {
	tracked, err := exec.Command("git", "-C", checkout, "ls-files", "-z").Output()
	if err != nil {
		return nil, fmt.Errorf("git -C %s ls-files: %w", checkout, err)
	}
	var hits []string
	for _, rel := range strings.Split(string(tracked), "\x00") {
		if rel == "" || strings.HasPrefix(rel, "third_party/") {
			continue
		}
		// The working tree's version when it exists: a slice's edits are
		// checked before they are committed; HEAD's otherwise.
		path := filepath.Join(checkout, rel)
		data, err := os.ReadFile(path)
		if err != nil {
			if data, err = exec.Command("git", "-C", checkout, "cat-file", "blob", "HEAD:"+rel).Output(); err != nil {
				continue // deleted in the working tree and absent at HEAD
			}
		}
		if !utf8.Valid(data) {
			continue // binary
		}
		for i, line := range strings.Split(string(data), "\n") {
			for _, pattern := range hostPathPatterns {
				if strings.Contains(uncommented(line), pattern) {
					hits = append(hits, fmt.Sprintf("%s:%d: %s", rel, i+1, strings.TrimSpace(line)))
				}
			}
		}
	}
	return hits, nil
}

// TestNoHostScratchPathInTrackedFiles keeps the maintenance and test scripts
// from naming one host's scratch directory: the scratch root is
// $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch.
func TestNoHostScratchPathInTrackedFiles(t *testing.T) {
	// The test runs in cmd/build-snapshotter/ (repo_layout keeps Go sources
	// there); the checkout is two levels up.
	checkout, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	hits, err := hostPathHits(checkout)
	if err != nil {
		t.Fatal(err)
	}
	if len(hits) != 0 {
		t.Fatalf("tracked files name a host's scratch directory in code (use tests/scratch_paths.py or tests/scratch_root.sh: $OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch):\n%s",
			strings.Join(hits, "\n"))
	}
}

// TestNoHostScratchPathSeesCodeOnly shows the rule sees a path in code and
// not the same text in a comment.
func TestNoHostScratchPathSeesCodeOnly(t *testing.T) {
	// Built here, not written out, so that this file does not match itself.
	p, a := hostPathPatterns[0], hostPathPatterns[1]
	cases := []struct {
		line string
		hit  bool
	}{
		{"work=${SELFTEST_WORK:-" + a + "/overlayfs-pipeline/service/selftest}", true},
		{"fuse = os.path.expanduser('" + p + "/overlayfs-pipeline/fuse-build/fuse')", true},
		{"# Adapted from a probe (" + a + "/ovlreview/xtest-layers.sh).", false},
		{`LABEL="` + p + `/x" # the machine of ` + p, true},
		{"x=1 // moved from " + a, false},
		{`echo "${v#` + a + `}"`, true},
		{"// Compaction (measured basis: " + a + "/deltaexp)", false},
	}
	for i, c := range cases {
		hit := false
		for _, pattern := range hostPathPatterns {
			hit = hit || strings.Contains(uncommented(c.line), pattern)
		}
		if hit != c.hit {
			t.Errorf("case %d %q: hit = %v, want %v", i, c.line, hit, c.hit)
		}
	}
}
