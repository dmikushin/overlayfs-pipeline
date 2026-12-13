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
