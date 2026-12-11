package engine

// globCase must equal fnmatch.fnmatchcase, which folder_rechain.py matches
// ignored-work globs with. Each row below was measured with Python:
// fnmatch.fnmatchcase(name, pattern). The '^' rows are the ones a
// hand-written port gets wrong: fnmatchcase negates on '!' only, so '^' is an
// ordinary class member.

import (
	"fmt"
	"testing"
)

func TestGlobCaseMatchesFnmatchcase(t *testing.T) {
	cases := []struct {
		pattern, name string
		want          bool
	}{
		// '*' crosses '/' (filepath.Match would not) and matches the empty run.
		{"*", "build/keep.local", true},
		{"*.local", "build/keep.local", true},
		{"build/*", "build/keep.local", true},
		{"*.local", "build/keep.o", false},
		// '?' is one character.
		{"?bc", "abc", true},
		{"?bc", "bc", false},
		// A class, negation with '!'.
		{"[!a]bc", "bbc", true},
		{"[!a]bc", "abc", false},
		{"[a-c]x", "bx", true},
		{"[a-c]x", "dx", false},
		// '^' is literal, never negation (measured: fnmatchcase('abc', '[^a]bc')
		// is True and fnmatchcase('^bc', '[^a]bc') is True too).
		{"[^a]bc", "abc", true},
		{"[^a]bc", "bbc", false},
		{"[^a]bc", "^bc", true},
		{"[a^]bc", "^bc", true},
		{"[a^]bc", "bbc", false},
		// An unclosed class is a literal '['.
		{"a[b", "a[b", true},
		{"a[b", "ab", false},
	}
	for _, c := range cases {
		t.Run(fmt.Sprintf("%s_%s", c.pattern, c.name), func(t *testing.T) {
			if got := globCase(c.pattern, c.name); got != c.want {
				t.Errorf("globCase(%q, %q) = %v, want %v (fnmatchcase)", c.pattern, c.name, got, c.want)
			}
		})
	}
}

// buildOutputs deletes the ignored files under a build directory that no
// ignored-work glob keeps. It matches the globs with fnmatchcase, as
// folder_rechain.py:325 does, so a '*' crosses '/': '*.local' keeps
// build/keep.local (filepath.Match would delete it, while the shadow keeps it
// as work under the same glob -- the two would disagree about one file).
func TestBuildOutputsKeepsWorkMatchedTheWayPythonDoes(t *testing.T) {
	ignored := []string{"build/keep.local", "build/out.o", "build/sub/deep.local"}
	have := buildOutputs(ignored, []string{"build"}, []string{"*.local"})
	want := []string{"build/out.o"}
	if fmt.Sprint(have) != fmt.Sprint(want) {
		t.Fatalf("buildOutputs kept %v, want %v: '*.local' is work under a build directory (fnmatchcase crosses '/')", have, want)
	}
	// A glob equal to the path keeps it; a glob matching nothing keeps nothing.
	if have := buildOutputs([]string{"build/x.o"}, []string{"build"}, []string{"build/x.o"}); len(have) != 0 {
		t.Errorf("an exact glob did not keep its file: %v", have)
	}
	if have := buildOutputs([]string{"build/x.o", "src/y.o"}, []string{"build"}, nil); fmt.Sprint(have) != "[build/x.o]" {
		t.Errorf("without build directories only the build path's files go: %v", have)
	}
}
