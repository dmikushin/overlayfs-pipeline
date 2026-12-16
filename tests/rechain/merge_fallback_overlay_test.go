package engine

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"testing"
)

func TestRecordedMergeFallback(t *testing.T) {
	root := t.TempDir()
	bin := filepath.Join(root, "bin")
	if err := os.Mkdir(bin, 0700); err != nil {
		t.Fatal(err)
	}
	script := filepath.Join(bin, "git")
	body := `#!/bin/sh
case "$*" in
*merge-tree*) printf 'tree\n'; printf 'unnamed conflict\n' >&2; exit 1;;
*ls-tree*) case "$RECHAIN_CASE" in lsfail) printf 'ls failed\n' >&2; exit 7;; marker) printf '100644 blob blobmarker\tmarked\000100644 blob blobplain\tplain\000';; *) printf '100644 blob blobplain\tplain\000';; esac;;
*cat-file*blobmarker*) printf '<<<<<<< ours\n';;
*cat-file*) printf 'ordinary\n';;
esac
`
	if err := os.WriteFile(script, []byte(body), 0700); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", bin+":"+os.Getenv("PATH"))
	r := &folderRecord{ID: "f", Git: &folderGit{Repo: root, EmptyHooks: root, Canonical: root}}
	x := &rechainRunner{r: r, store: root}
	for _, name := range []string{"marker", "none", "lsfail"} {
		t.Run(name, func(t *testing.T) {
			t.Setenv("RECHAIN_CASE", name)
			tree, paths, err := x.merge(root, "base", "ours", "theirs")
			sort.Strings(paths)
			got := fmt.Sprintf("%s|%s|%v", tree, joinRecordedPaths(paths), err)
			if err != nil {
				got = "ERR " + err.Error()
			}
			t.Log(got)
		})
	}
}

func joinRecordedPaths(paths []string) string {
	if len(paths) == 0 {
		return ""
	}
	return paths[0]
}
