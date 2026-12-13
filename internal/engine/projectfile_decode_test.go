package engine

import (
	"fmt"
	"regexp"
	"strings"
	"testing"
)

// decodeErrors: a project file with n unknown keys (each a line of its own)
// or n copies of a known key.
func decodeErrors(n int) (unknown, duplicate string) {
	var u, d strings.Builder
	u.WriteString("version: 1\nproject: p\n")
	for i := 0; i < n; i++ {
		fmt.Fprintf(&u, "unknown_%d: x\n", i)
	}
	d.WriteString("version: 1\n")
	for i := 0; i < n; i++ {
		d.WriteString("project: p\n")
	}
	return u.String(), d.String()
}

// A decode that fails lists the same bounded number of problems a schema
// refusal does: the file is the client's, so its number of errors must not
// set the size of the refusal.
func TestProjectFileDecodeErrorsBounded(t *testing.T) {
	cfg := &Config{ProjectPaths: []string{"/srv"}}
	unknown, duplicate := decodeErrors(7000)
	for name, yml := range map[string]string{"unknown keys": unknown, "duplicate keys": duplicate} {
		_, err := parseProjectFile(cfg, []byte(yml))
		if err == nil {
			t.Fatalf("%s: the file must be refused", name)
		}
		if got := len(err.Error()); got >= 1024 {
			t.Fatalf("%s: refusal is %d bytes, want under 1 KiB: %.200s...", name, got, err.Error())
		}
		// Whatever yaml.v3 reported, the refusal lists maxProblems of its lines
		// and counts the rest: 6990 unknown keys are 10 errors (the type
		// decoder stops at its limit), 7000 duplicated keys are many more.
		if !regexp.MustCompile(`\n  and [0-9]+ more$`).MatchString(err.Error()) {
			t.Fatalf("%s: refusal drops the count of the problems it did not list: %.300s", name, err.Error())
		}
		t.Logf("%s: refusal is %d bytes", name, len(err.Error()))
	}
}

// TestProjectFileDecodeErrorsBytesBounded: the byte bound applies to a decode
// error too. Ten unknown keys of about 1000 bytes each are ten lines of the
// decoder's own making; their length is the client's, so the refusal must
// stop listing them once its lines reach problemsBudget, as a schema refusal
// does, not only after maxProblems lines.
func TestProjectFileDecodeErrorsBytesBounded(t *testing.T) {
	cfg := &Config{ProjectPaths: []string{"/srv"}}
	var yml strings.Builder
	yml.WriteString("version: 1\nproject: p\n")
	for i := range 10 {
		fmt.Fprintf(&yml, "unknown_%d_%s: x\n", i, strings.Repeat("k", 990))
	}
	_, err := parseProjectFile(cfg, []byte(yml.String()))
	if err == nil {
		t.Fatal("the file must be refused: its keys are unknown")
	}
	msg := err.Error()
	if got := len(msg); got >= 1024 {
		t.Fatalf("refusal is %d bytes, want under 1 KiB", got)
	}
	// One line of ~1000 bytes fills the budget on its own: the first is
	// listed, the other nine are counted.
	if !strings.HasSuffix(msg, "\n  and 9 more") {
		t.Fatalf("refusal does not count the lines it did not list: %.200q", msg[max(0, len(msg)-200):])
	}
	assertUnder1KiB(t, "10 unknown keys of 1000 bytes", "up", "project file: "+msg)
}

// TestProjectFileDuplicateKeyCount: yaml.v3 reports one repeated key N times
// as N-1 errors that differ only in their lines; the reader made one mistake,
// and the refusal counts it once. The count restated after the listed line is
// then of the keys, not of the lines.
func TestProjectFileDuplicateKeyCount(t *testing.T) {
	cfg := &Config{ProjectPaths: []string{"/srv"}}
	for _, n := range []int{2, 20, 70, 7000} {
		var yml strings.Builder
		yml.WriteString("version: 1\n")
		for range n {
			yml.WriteString("project: p\n")
		}
		_, err := parseProjectFile(cfg, []byte(yml.String()))
		if err == nil {
			t.Fatalf("n=%d: the file must be refused", n)
		}
		msg := err.Error()
		if lines := strings.Count(msg, "already defined at line"); lines != 1 {
			t.Fatalf("n=%d: %d lines name one key, want 1: %.200q", n, lines, msg)
		}
		want := fmt.Sprintf("\n  and %d more", n-2)
		if n == 2 {
			want = ""
		}
		if !strings.HasSuffix(msg, want) {
			t.Errorf("n=%d: %d lines, want %d and the count %q: %.200q", n, 1, n-2, want, msg[max(0, len(msg)-200):])
		}
		assertUnder1KiB(t, fmt.Sprintf("%d copies of a key", n), "up", "project file: "+msg)
	}
}
