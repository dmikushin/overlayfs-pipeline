package main

import (
	"slices"
	"testing"

	"github.com/containerd/containerd/v2/core/mount"
)

// TestFolderRequests: the control socket's schema of folder requests.
func TestFolderRequests(t *testing.T) {
	oid := "0123456789abcdef0123456789abcdef01234567"
	for _, req := range [][]string{
		{"folder", "-op", "create", "-project", "p", "-json"},
		{"folder", "-op", "create", "-project", "p", "-id", "w1", "-base", oid, "-objects-fd", "3"},
		{"folder", "-op", "rechain", "-id", "w1", "-base", oid},
		{"folder", "-op", "release", "-id", "w1"},
		{"folder", "-op", "ls"},
	} {
		extra := 0
		if slices.Contains(req, "-objects-fd") {
			extra = 1
		}
		if err := checkRequest(req, extra); err != nil {
			t.Errorf("checkRequest %v refused: %v", req, err)
		}
	}
	for _, req := range [][]string{
		{"folder", "-op", "delete", "-id", "w1"},
		{"folder", "-op", "release", "-id", "../x"},
		{"folder", "-op", "release", "-id", "W1"},
		{"folder", "-op", "create", "-project", "p", "-base", "HEAD"},
		{"folder", "-op", "ls", "-config", "/x"},
		{"folder", "-id", "w1"},
	} {
		if err := checkRequest(req, 0); err == nil {
			t.Errorf("checkRequest %v accepted", req)
		}
	}
	if err := checkRequest([]string{"folder", "-op", "create", "-project", "p", "-base", oid, "-objects-fd", "3"}, 0); err == nil {
		t.Error("checkRequest accepted -objects-fd without a descriptor")
	}
}

// TestMountLowers: the lowers of a view, top first, from either mount form.
func TestMountLowers(t *testing.T) {
	got, err := mountLowers([]mount.Mount{{Type: "overlay", Source: "overlay", Options: []string{"index=off", "lowerdir=/s/3/fs:/s/2/fs:/s/1/fs"}}})
	if err != nil || !slices.Equal(got, []string{"/s/3/fs", "/s/2/fs", "/s/1/fs"}) {
		t.Errorf("overlay view: %v %v", got, err)
	}
	got, err = mountLowers([]mount.Mount{{Type: "bind", Source: "/s/1/fs", Options: []string{"ro", "rbind"}}})
	if err != nil || !slices.Equal(got, []string{"/s/1/fs"}) {
		t.Errorf("bind view: %v %v", got, err)
	}
	if _, err := mountLowers([]mount.Mount{{Type: "overlay", Options: []string{"ro"}}}); err == nil {
		t.Error("a view without lowerdir accepted")
	}
}
