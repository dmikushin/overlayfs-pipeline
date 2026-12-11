package engine

import (
	"bytes"
	"strings"
	"testing"
)

// Every exported kill point is unique per variable and names its family,
// variable and at least one site; the output has four tab-separated fields.
func TestJournalPointsExport(t *testing.T) {
	var buf bytes.Buffer
	if err := printJournalPoints(&buf); err != nil {
		t.Fatal(err)
	}
	seen := map[string]bool{}
	lines := strings.Split(strings.TrimSuffix(buf.String(), "\n"), "\n")
	for _, line := range lines {
		f := strings.Split(line, "\t")
		if len(f) != 4 || f[0] == "" || f[1] == "" || f[2] == "" || f[3] == "" {
			t.Fatalf("malformed journal point %q", line)
		}
		if seen[f[2]+"="+f[1]] {
			t.Fatalf("kill point %s=%s exported twice", f[2], f[1])
		}
		seen[f[2]+"="+f[1]] = true
	}
	if len(lines) < len(StoreRecoverySteps)+1 {
		t.Fatalf("only %d journal points", len(lines))
	}
}
