package engine

// O4: the snapshots of an overlay folder's upper, on real mounts of the pinned
// fork. The jobs are run as their units run them (overlaySnapshotJob,
// overlayRestoreJob); the units around them are tests/folder_acceptance.py
// --only overlay's.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// snapshotFixture is an overlay folder on one lower, mounted with its own
// options. The upper of a test must not be below a mount of its own.
func snapshotFixture(t *testing.T, maxUpper uint64) (*Config, *folderRecord, string) {
	t.Helper()
	fov := testFuseOverlayfs(t)
	// The control socket's path has a limit of 107 bytes, which a test's own
	// temporary name can use up.
	d, err := os.MkdirTemp("", "snap")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if err := removeTree(d); err != nil {
			t.Error(err)
		}
	})
	testOwnFuse(t, d)
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ShadowRoot: filepath.Join(d, "disk"), Folders: filepath.Join(d, "run"),
		Control: filepath.Join(d, "snaptest", "control.sock"), LockTimeoutSeconds: 5}
	lower := filepath.Join(d, "lower")
	r := &folderRecord{ID: "o", Project: "ov", Kind: overlayKindName, OwnerUID: os.Getuid(), OwnerGID: os.Getgid(),
		Store: cfg.folderStore("o"), Parent: filepath.Join(cfg.foldersDir(), "o"), Mount: filepath.Join(cfg.foldersDir(), "o", "p"),
		Generation: "ov.1.dir-1", Lowers: []string{lower}, Views: 1, View: "folder-o-1", MaxUpperBytes: maxUpper, TrashMaxBytes: 1 << 20}
	for _, dir := range []string{cfg.State, cfg.folderStateDir(), cfg.lockDir(), cfg.foldersDir(), r.Store, lower,
		filepath.Join(lower, "gone"), filepath.Join(lower, "opaque")} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	for _, f := range []string{"deleted", "changed", "gone/x", "opaque/low", "kept"} {
		if err := os.WriteFile(filepath.Join(lower, f), []byte("low\n"), 0644); err != nil {
			t.Fatal(err)
		}
	}
	if err := folderPrepareDirs(cfg, r); err != nil {
		t.Fatal(err)
	}
	mountSnapshotFolder(t, r, fov)
	return cfg, r, fov
}

func mountSnapshotFolder(t *testing.T, r *folderRecord, fov string) {
	t.Helper()
	if err := startFolderFuse(fov, folderMountOptionsWith(r, overlayFolder{}.ClassifierOptions(r)), r.Mount); err != nil {
		t.Fatal(err)
	}
}

func mustAll(t *testing.T, errs ...error) {
	t.Helper()
	for _, err := range errs {
		if err != nil {
			t.Fatal(err)
		}
	}
}

// snapshotNow runs the snapshot job for snapshot N and records its answer.
func snapshotNow(t *testing.T, cfg *Config, r *folderRecord, fov, n string) {
	t.Helper()
	dir := filepath.Join(cfg.overlaySnapshotsDir(r.Project, r.ID), n)
	r.Pending = &folderPending{Op: "snapshot", Dir: dir}
	var out bytes.Buffer
	if err := overlaySnapshotJob(r, fov, &out); err != nil {
		t.Fatal(err)
	}
	r.Pending = nil
	var a snapshotAnswer
	if err := json.Unmarshal(out.Bytes(), &a); err != nil {
		t.Fatalf("the job's report %q: %v", out.String(), err)
	}
	r.Snapshot = &overlaySnapshot{Dir: dir, Taken: time.Now().UTC().Format(time.RFC3339Nano), Entries: a.Entries, Sockets: a.Sockets}
	t.Logf("snapshot: %s", strings.TrimSpace(out.String()))
}

// treeLines lists what a copy of a tree must keep of every entry.
func treeLines(t *testing.T, root string) []string {
	t.Helper()
	var out []string
	links := map[uint64][]string{}
	err := filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(root, path)
		var st unix.Stat_t
		if err := unix.Lstat(path, &st); err != nil {
			return err
		}
		line := fmt.Sprintf("%q %o %d:%d rdev=%d mtime=%d", rel, st.Mode, st.Uid, st.Gid, st.Rdev, st.Mtim.Nano())
		switch {
		case d.Type().IsRegular():
			data, err := os.ReadFile(path)
			if err != nil {
				return err
			}
			line += fmt.Sprintf(" size=%d sparse=%v sha=%x", st.Size, st.Blocks*512 < st.Size, sha256.Sum256(data))
		case d.Type()&fs.ModeSymlink != 0:
			to, _ := os.Readlink(path)
			line += " -> " + to
		}
		buf := make([]byte, 4096)
		if n, err := unix.Llistxattr(path, buf); err == nil {
			names := strings.Split(strings.TrimRight(string(buf[:n]), "\x00"), "\x00")
			sort.Strings(names)
			for _, x := range names {
				if x == "" {
					continue
				}
				v := make([]byte, 4096)
				m, err := unix.Lgetxattr(path, x, v)
				if err != nil {
					return err
				}
				line += fmt.Sprintf(" %s=%q", x, v[:m])
			}
		}
		if !d.IsDir() {
			links[st.Ino] = append(links[st.Ino], rel)
		}
		out = append(out, line)
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	var groups []string
	for _, names := range links {
		if len(names) > 1 {
			groups = append(groups, fmt.Sprintf("links %q", names))
		}
	}
	sort.Strings(groups)
	return append(out, groups...)
}

func sameTree(t *testing.T, what string, want, got []string) {
	t.Helper()
	if len(want) < 12 {
		t.Fatalf("%s: only %d entries: too few to prove anything", what, len(want))
	}
	w, g := strings.Join(want, "\n"), strings.Join(got, "\n")
	if w != g {
		t.Fatalf("%s:\nwant\n%s\ngot\n%s", what, w, g)
	}
}

// writeShapes makes, through the mount, what an upper can hold.
func writeShapes(t *testing.T, mnt string) {
	t.Helper()
	p := func(s string) string { return filepath.Join(mnt, s) }
	mustAll(t, os.Remove(p("deleted")), os.RemoveAll(p("gone")), os.RemoveAll(p("opaque")), os.Mkdir(p("opaque"), 0755),
		os.WriteFile(p("opaque/new"), []byte("new"), 0644), os.WriteFile(p("changed"), []byte("changed\n"), 0644),
		os.Mkdir(p("d"), 0755), os.WriteFile(p("d/big"), bytes.Repeat([]byte("0123456789abcdef"), 1<<18), 0644),
		os.Link(p("d/big"), p("d/hard")), os.Symlink("nowhere", p("sym")), unix.Mkfifo(p("fifo"), 0640),
		os.WriteFile(p("exe"), []byte("#!/bin/sh\n"), 0644), os.Chmod(p("exe"), 0755),
		unix.Setxattr(p("exe"), "user.key", []byte("a\x00b"), 0), os.WriteFile(p("sparse"), []byte("x"), 0644),
		os.Truncate(p("sparse"), 8<<20), os.Chtimes(p("d/big"), time.Unix(1111111111, 5), time.Unix(1222222222, 987654321)))
	fd, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	mustAll(t, err)
	defer unix.Close(fd)
	mustAll(t, unix.Bind(fd, &unix.SockaddrUnix{Name: p("sock")}))
}

// TestOverlaySnapshotRoundTripAfterRelease: an upper snapshotted while mounted,
// kept by the release and restored after the store is gone is the same upper,
// shows the same tree, and counts against max_upper_bytes.
func TestOverlaySnapshotRoundTripAfterRelease(t *testing.T) {
	cfg, r, fov := snapshotFixture(t, 32<<20)
	writeShapes(t, r.Mount)
	upper, view := treeLines(t, r.upper()), treeLines(t, r.Mount)
	snapshotNow(t, cfg, r, fov, "1")
	if len(r.Snapshot.Sockets) != 1 || r.Snapshot.Sockets[0] != "sock" {
		t.Fatalf("sockets = %q, want the one named", r.Snapshot.Sockets)
	}
	sameTree(t, "the snapshot against the upper", upper, treeLines(t, r.Snapshot.Dir))

	// The release: the mount and the store go, the snapshot stays.
	mustAll(t, releaseFuseUnder(r.Mount), os.RemoveAll(r.Store))
	kept := releasedSnapshot(cfg, r)
	for range 2 { // again, as after a kill
		mustAll(t, keepReleasedSnapshot(cfg, r))
	}
	if fileExists(cfg.overlaySnapshotsDir(r.Project, r.ID)) {
		t.Fatal("the released folder's snapshots directory is still there")
	}
	var rec folderRecord
	data, err := os.ReadFile(filepath.Join(kept, "record.json"))
	mustAll(t, err, json.Unmarshal(data, &rec))
	if rec.Generation != r.Generation {
		t.Fatalf("the kept record names version %q, want %q", rec.Generation, r.Generation)
	}

	// A new store, filled from what the release kept.
	r.Pending = &folderPending{Op: "restore", Dir: filepath.Join(kept, "upper")}
	mustAll(t, os.MkdirAll(r.Store, 0700), overlayRestoreJob(r, fov))
	sameTree(t, "the restored upper", upper, treeLines(t, r.upper()))
	mustAll(t, overlayRestoreJob(r, fov)) // again, as after a kill: the upper stays
	r.Pending = nil
	mountSnapshotFolder(t, r, fov)
	got := treeLines(t, r.Mount)
	sameTree(t, "the restored view", view, got)
	for _, f := range []string{"deleted", "gone", "opaque/low"} {
		if fileExists(filepath.Join(r.Mount, f)) {
			t.Errorf("the deleted lower entry %s came back", f)
		}
	}
	// 4 MiB are restored and the sparse file counts by its size or its blocks;
	// either way 32 MiB more do not fit into the cap of 32 MiB.
	if err := os.WriteFile(filepath.Join(r.Mount, "over"), make([]byte, 32<<20), 0644); err == nil {
		t.Error("a write above max_upper_bytes succeeded after the restore")
	}
}

const (
	writerBlock  = 256 << 10
	writerBlocks = 256
)

// startRingWriter writes, through MNT, one block after another round a ring of
// two files: write N fills one block with the number N. At any instant the
// blocks hold the last writerBlocks numbers.
func startRingWriter(t *testing.T, mnt string) (stop func() uint64) {
	t.Helper()
	var files [2]*os.File
	for i := range files {
		f, err := os.Create(filepath.Join(mnt, fmt.Sprintf("ring%d", i)))
		mustAll(t, err)
		files[i] = f
	}
	block := make([]byte, writerBlock)
	write := func(n uint64) error {
		for i := 0; i < len(block); i += 8 {
			binary.LittleEndian.PutUint64(block[i:], n)
		}
		k := int64(n % writerBlocks)
		_, err := files[k%2].WriteAt(block, k/2*writerBlock)
		return err
	}
	for n := uint64(0); n < writerBlocks; n++ {
		mustAll(t, write(n))
	}
	quit, done := make(chan struct{}), make(chan uint64)
	go func() {
		n := uint64(writerBlocks)
		for ; ; n++ {
			select {
			case <-quit:
				done <- n
				return
			default:
			}
			if err := write(n); err != nil {
				t.Errorf("write %d: %v", n, err)
				<-quit
				done <- n
				return
			}
		}
	}()
	return func() uint64 {
		close(quit)
		n := <-done
		files[0].Close()
		files[1].Close()
		return n
	}
}

// ringTear says how the ring in DIR is not one instant of the writer, "" when
// it is: a block is one number throughout (a write of 256 KiB may be split into
// smaller requests, so the newest block may be half new), and the numbers are
// consecutive.
func ringTear(dir string) (string, uint64) {
	first, last := make([]uint64, writerBlocks), make([]uint64, writerBlocks)
	var newest uint64
	for i := range 2 {
		data, err := os.ReadFile(filepath.Join(dir, fmt.Sprintf("ring%d", i)))
		if err != nil {
			return err.Error(), 0
		}
		if len(data) != writerBlock*writerBlocks/2 {
			return fmt.Sprintf("ring%d has %d bytes", i, len(data)), 0
		}
		for b := range writerBlocks / 2 {
			blk := data[b*writerBlock : (b+1)*writerBlock]
			k := 2*b + i
			first[k] = binary.LittleEndian.Uint64(blk)
			last[k] = binary.LittleEndian.Uint64(blk[writerBlock-8:])
			newest = max(newest, first[k], last[k])
		}
	}
	for k := range uint64(writerBlocks) {
		// The number block K holds after write NEWEST.
		want := newest - (newest-k)%writerBlocks
		if first[k] == want && last[k] == want {
			continue
		}
		if want == newest && first[k] == want && last[k] == want-writerBlocks {
			continue // the write in progress
		}
		return fmt.Sprintf("block %d holds %d..%d after write %d, want %d", k, first[k], last[k], newest, want), newest
	}
	return "", newest
}

// TestOverlaySnapshotOfALiveWriterIsOneInstant: snapshots taken while a client
// writes hold the upper after one of its writes. The control reads the same
// upper from outside, as tar does, under the same writer: the test must see
// that copy torn, or it could not see a torn snapshot either.
func TestOverlaySnapshotOfALiveWriterIsOneInstant(t *testing.T) {
	cfg, r, fov := snapshotFixture(t, 256<<20)
	stop := startRingWriter(t, r.Mount)
	var at []uint64
	var torn []string
	for i := range 8 {
		snapshotNow(t, cfg, r, fov, fmt.Sprint(i+1))
		tear, n := ringTear(r.Snapshot.Dir)
		if tear != "" {
			torn = append(torn, tear)
		}
		at = append(at, n)
	}
	control := ""
	for i := 0; i < 20 && control == ""; i++ {
		out := filepath.Join(cfg.State, "tar")
		mustAll(t, os.MkdirAll(out, 0700))
		// tar's own status is not looked at: 1 is "file changed as we read it".
		_ = exec.Command("sh", "-c", `tar -C "$1" -cf - ring0 ring1 | tar -C "$2" -xf -`, "sh", r.upper(), out).Run()
		control, _ = ringTear(out)
	}
	total := stop()
	t.Logf("snapshots after writes %v of %d; tar of the live upper: %s", at, total, control)
	if len(torn) > 0 {
		t.Fatalf("%d of 8 snapshots are not one instant: %s", len(torn), strings.Join(torn, "; "))
	}
	if at[0] == at[7] {
		t.Fatal("the writer made no write between the snapshots: nothing was live")
	}
	if control == "" {
		t.Fatal("20 tars of the live upper were whole: the check cannot see a torn copy")
	}
	if left, _ := os.ReadDir(filepath.Dir(r.Snapshot.Dir)); len(left) > 2 {
		t.Fatalf("%d snapshots are kept, want the recorded one and at most its predecessor", len(left))
	}
}

// TestOverlaySnapshotStateSettles: the copy changes the ctime of an entry its
// owner may not read; that is no change of the client's, and a change of the
// client's is one whatever times it sets.
func TestOverlaySnapshotStateSettles(t *testing.T) {
	cfg, r, fov := snapshotFixture(t, 32<<20)
	secret, plain := filepath.Join(r.Mount, "secret"), filepath.Join(r.Mount, "plain")
	mustAll(t, os.WriteFile(secret, []byte("s"), 0600), os.Chmod(secret, 0), os.Mkdir(filepath.Join(r.Mount, "shut"), 0700),
		os.WriteFile(filepath.Join(r.Mount, "shut", "in"), []byte("in"), 0600), os.Chmod(filepath.Join(r.Mount, "shut"), 0),
		os.WriteFile(plain, []byte("a"), 0644), os.Chtimes(plain, time.Now().Add(1000*time.Hour), time.Now().Add(1000*time.Hour)))
	l1, f1, err := overlayUpperState(r.upper())
	mustAll(t, err)
	snapshotNow(t, cfg, r, fov, "1")
	l2, f2, err := overlayUpperState(r.upper())
	mustAll(t, err)
	if l1 != l2 {
		t.Fatal("the snapshot itself reads as a change: every pass would take another")
	}
	if os.Geteuid() != 0 && f1 == f2 {
		t.Error("the snapshot changed no ctime: the loose state is not needed any more")
	}
	mustAll(t, os.WriteFile(filepath.Join(r.Mount, "late"), nil, 0644))
	if l3, f3, _ := overlayUpperState(r.upper()); l3 == l2 || f3 == f2 {
		t.Fatal("a new file beside one with a time in the future is no change of the state")
	}
	// The kept copy has the modes too; it must still be removable.
	mustAll(t, removeTree(r.Snapshot.Dir))
}

// TestOverlaySnapshotHasAStoreNoTimeStampShows: a store into a shared mapping
// may not have reached the upper, so the state reads unchanged and only a
// forced snapshot (takeOverlaySnapshot's FORCE, at release) has it.
func TestOverlaySnapshotHasAStoreNoTimeStampShows(t *testing.T) {
	cfg, r, fov := snapshotFixture(t, 32<<20)
	mustAll(t, os.WriteFile(filepath.Join(r.Mount, "map"), make([]byte, 4096), 0644))
	f, err := os.OpenFile(filepath.Join(r.Mount, "map"), os.O_RDWR, 0)
	mustAll(t, err)
	defer f.Close()
	m, err := unix.Mmap(int(f.Fd()), 0, 4096, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	mustAll(t, err)
	defer unix.Munmap(m)
	m[0] = 'a'
	mustAll(t, unix.Msync(m, unix.MS_SYNC))
	_, before, err := overlayUpperState(r.upper())
	mustAll(t, err)
	m[0] = 'b'
	_, after, err := overlayUpperState(r.upper())
	mustAll(t, err)
	if before != after {
		t.Error("the store shows in the state: FORCE is not needed")
	}
	snapshotNow(t, cfg, r, fov, "1")
	data, err := os.ReadFile(filepath.Join(r.Snapshot.Dir, "map"))
	if err != nil || len(data) == 0 || data[0] != 'b' {
		t.Fatalf("the snapshot holds %q, %v, want the mapped store", data[:min(1, len(data))], err)
	}
}

// TestOverlaySnapshotFailuresCarryTheForksReason: the fork's refusal and the
// absence of a daemon each reach the job's error, and neither prints a report.
func TestOverlaySnapshotFailuresCarryTheForksReason(t *testing.T) {
	cfg, r, fov := snapshotFixture(t, 32<<20)
	var out bytes.Buffer
	taken := filepath.Join(cfg.State, "there")
	mustAll(t, os.Mkdir(taken, 0700))
	err := askSnapshot(r, fov, taken, &out)
	if err == nil || !strings.Contains(err.Error(), taken+": File exists") || !strings.Contains(err.Error(), "(os error 17)") {
		t.Fatalf("a snapshot onto an existing directory: %v", err)
	}
	t.Log(err)
	mustAll(t, releaseFuseUnder(r.Mount))
	err = askSnapshot(r, fov, filepath.Join(cfg.State, "new"), &out)
	if err == nil || !strings.Contains(err.Error(), "gave no answer") || !strings.Contains(err.Error(), "refused") {
		t.Fatalf("a snapshot without a daemon: %v", err)
	}
	t.Log(err)
	if out.Len() != 0 {
		t.Fatalf("a failed snapshot reported %q", out.String())
	}
	// A restore from nothing leaves no upper that could pass for a restored one.
	mustAll(t, os.RemoveAll(r.upper()))
	r.Pending = &folderPending{Op: "restore", Dir: filepath.Join(cfg.State, "nothing")}
	if err := overlayRestoreJob(r, fov); err == nil || !strings.Contains(err.Error(), "nothing") || fileExists(r.upper()) {
		t.Fatalf("a restore from a missing snapshot: %v, upper exists: %v", err, fileExists(r.upper()))
	} else {
		t.Log(err)
	}
}

// TestOverlayCleanIsAnUpperWithoutWork: what the reaper may remove.
func TestOverlayCleanIsAnUpperWithoutWork(t *testing.T) {
	for _, c := range []struct {
		name  string
		files []string
		clean bool
	}{
		{"empty", nil, true},
		{"build output", []string{"a/build/o.o"}, true},
		{"beside a build directory", []string{"a/build/o.o", "a/src.c"}, false},
		{"ignored work in a build directory", []string{"a/build/x.keep"}, false},
		{"whiteout file", []string{".wh.gone"}, false},
	} {
		r := &folderRecord{ID: "o", Kind: overlayKindName, Store: t.TempDir(), BuildDirs: []string{"a/build"}, IgnoredWork: []string{"*.keep"}}
		mustAll(t, os.Mkdir(r.upper(), 0700))
		for _, f := range c.files {
			mustAll(t, os.MkdirAll(filepath.Dir(filepath.Join(r.upper(), f)), 0700), os.WriteFile(filepath.Join(r.upper(), f), nil, 0600))
		}
		clean, why, err := overlayFolder{}.Clean(context.Background(), nil, r)
		if err != nil || clean != c.clean || clean != (why == "") {
			t.Errorf("%s: clean=%v why=%q err=%v, want clean=%v", c.name, clean, why, err, c.clean)
		}
	}
}

// TestControlSocketIsTheOverlayKinds: control= switches the writeback cache
// and passthrough off, so a git folder must not get it.
func TestControlSocketIsTheOverlayKinds(t *testing.T) {
	if got := folderMountOptions(&folderRecord{Kind: overlayKindName, Store: "/s"}); !strings.HasSuffix(got, ",control=/s/control.sock") {
		t.Errorf("an overlay folder's options: %q", got)
	}
	if got := folderMountOptions(&folderRecord{Kind: "git", Store: "/s", Git: &folderGit{Repo: "/p/folders/g.git"}}); strings.Contains(got, "control=") {
		t.Errorf("a git folder's options: %q", got)
	}
}
