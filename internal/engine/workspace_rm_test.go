package engine

// `workspace rm NAME [--discard]` (WORKSPACE-SPEC §4): a stopped container
// goes with its record and its folders; a running one, a leased folder and a
// folder that is not proven clean are refused. The manager and the daemon are
// the fixture's scripted ones (workspace_test.go, workspace_up_test.go).

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// rmRecord writes NAME's record with one attachment on git base p.
func rmRecord(t *testing.T, name string) (folder string) {
	t.Helper()
	folder = workspaceFolderID(os.Getuid(), name, "p")
	if err := saveWorkspaceRecord(&workspaceRecord{Name: name, UID: os.Getuid(), Unit: workspaceUnit(name),
		Attachments: []workspaceAttachment{{Git: "p", Target: "/work", Folder: folder}},
		Caches:      []workspaceCache{}}); err != nil {
		t.Fatal(err)
	}
	return folder
}

// rmUnit puts UNIT in STATE for the scripted manager.
func rmUnit(t *testing.T, f *workspaceFixture, unit, state string) {
	t.Helper()
	if err := os.WriteFile(filepath.Join(f.home, "bin", "systemctl.units"), []byte(unit+" "+state+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
}

// rmFolders is the `folder ls --json` reply: one folder, with SHADOW (a JSON
// object) or no shadow at all when SHADOW is empty, and optionally leased.
func rmFolders(folder, shadow string, lease bool) string {
	entry := fmt.Sprintf(`{"id":%q,"mount":"/mnt","project":"p"`, folder)
	if shadow != "" {
		entry += `,"shadow":` + shadow
	}
	if lease {
		entry += fmt.Sprintf(`,"lease":{"pid":%d,"live":true}`, os.Getpid())
	}
	return `{"folders":[` + entry + `}]}`
}

func TestWorkspaceRmRefusesRunning(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	folder := rmRecord(t, "c1")
	rmUnit(t, f, workspaceUnit("c1"), "active")
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, rmFolders(folder, `{"clean":true}`, false))

	err := workspaceRm(context.Background(), "c1", false)
	if err == nil || !strings.Contains(err.Error(), "is running") || !strings.Contains(err.Error(), "workspace down c1") {
		t.Fatalf("rm of a running container: %v, want a refusal naming down", err)
	}
	if strings.Contains(strings.Join(stub.calls(), "\n"), "-op release") {
		t.Fatalf("rm released a folder of a running container: %v", stub.calls())
	}
	if rec, _ := loadWorkspaceRecord("c1"); rec == nil {
		t.Fatal("rm of a running container removed its record")
	}
}

func TestWorkspaceRmRefusesRetainedChanges(t *testing.T) {
	for _, c := range []struct{ name, shadow, want string }{
		{"dirty", `{"clean":false}`, "uncommitted changes"},
		{"gitwork", `{"clean":true,"git_work":["stash@{0}"]}`, "stash@{0}"},
		{"ignored", `{"clean":true,"ignored_work":["build/out.o"]}`, "build/out.o"},
		{"noshadow", ``, "cannot be proven clean"},
	} {
		t.Run(c.name, func(t *testing.T) {
			f := newWorkspaceFixture(t)
			f.setenv()
			folder := rmRecord(t, "c1")
			rmUnit(t, f, workspaceUnit("c1"), "inactive")
			stub := &daemonStub{}
			stub.start(t)
			stub.want([]string{"-op", "ls"}, rmFolders(folder, c.shadow, false))

			err := workspaceRm(context.Background(), "c1", false)
			if err == nil || !strings.Contains(err.Error(), "--discard") ||
				!strings.Contains(err.Error(), "folder "+folder) || !strings.Contains(err.Error(), c.want) {
				t.Fatalf("rm without --discard: %v, want a refusal naming the folder, %q and --discard", err, c.want)
			}
			if strings.Contains(strings.Join(stub.calls(), "\n"), "-op release") {
				t.Fatalf("rm released a folder with retained changes: %v", stub.calls())
			}
			if rec, _ := loadWorkspaceRecord("c1"); rec == nil {
				t.Fatal("a refused rm removed the record")
			}
		})
	}
}

// TestWorkspaceRmOfAnOverlayFolderGoesByItsChanges: an overlay folder has no
// shadow; the service's reading of its upper decides.
func TestWorkspaceRmOfAnOverlayFolderGoesByItsChanges(t *testing.T) {
	for _, c := range []struct{ name, changes, want string }{
		{"clean", `{"clean":true}`, ""},
		{"file", `{"clean":false,"paths":["w.txt"]}`, "w.txt"},
		{"whiteout", `{"clean":false,"paths":["o.txt (deleted)"]}`, "o.txt (deleted)"},
		{"unreadable", `{"clean":false,"error":"its upper /u is gone"}`, "cannot be read: its upper /u is gone"},
		{"an older service", ``, "cannot be proven clean"},
	} {
		t.Run(c.name, func(t *testing.T) {
			f := newWorkspaceFixture(t)
			f.setenv()
			folder := rmRecord(t, "c1")
			rmUnit(t, f, workspaceUnit("c1"), "inactive")
			stub := &daemonStub{}
			stub.start(t)
			reply := rmFolders(folder, "null", false)
			if c.changes != "" {
				reply = strings.Replace(reply, `"shadow":null`, `"shadow":null,"changes":`+c.changes, 1)
			}
			stub.want([]string{"-op", "ls"}, reply)
			stub.want([]string{"-op", "release"}, `{"id":"x"}`)
			_, err := captureStdout(func() error { return workspaceRm(context.Background(), "c1", false) })
			released := strings.Contains(strings.Join(stub.calls(), "\n"), "-op release")
			if c.want == "" {
				if err != nil || !released {
					t.Fatalf("rm of a clean overlay folder: %v, released=%v", err, released)
				}
				return
			}
			if err == nil || released || !strings.Contains(err.Error(), c.want) || !strings.Contains(err.Error(), "--discard") {
				t.Fatalf("rm: %v, released=%v, want a refusal with %q", err, released, c.want)
			}
		})
	}
}

func TestWorkspaceRmDiscardRemoves(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	folder := rmRecord(t, "c1")
	rmUnit(t, f, workspaceUnit("c1"), "inactive")
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, rmFolders(folder, `{"clean":false}`, false))
	stub.want([]string{"-op", "release"}, `{"id":"x"}`)

	out, err := captureStdout(func() error { return workspaceRm(context.Background(), "c1", true) })
	if err != nil {
		t.Fatal(err)
	}
	joined := strings.Join(stub.calls(), "\n")
	if !strings.Contains(joined, "-op release -id "+folder) {
		t.Fatalf("rm --discard did not release the folder; the daemon was asked:\n%s", joined)
	}
	if rec, _ := loadWorkspaceRecord("c1"); rec != nil {
		t.Fatalf("rm --discard left the record: %+v", rec)
	}
	if !strings.Contains(out, "container c1 removed") || !strings.Contains(out, "gits kept: p") {
		t.Fatalf("rm printed %q", out)
	}
}

func TestWorkspaceRmCleanRemoves(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	folder := rmRecord(t, "c1")
	rmUnit(t, f, workspaceUnit("c1"), "inactive")
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, rmFolders(folder, `{"clean":true}`, false))
	stub.want([]string{"-op", "release"}, `{"id":"x"}`)

	if _, err := captureStdout(func() error { return workspaceRm(context.Background(), "c1", false) }); err != nil {
		t.Fatalf("rm of a folder its shadow proves clean: %v", err)
	}
	if !strings.Contains(strings.Join(stub.calls(), "\n"), "-op release -id "+folder) {
		t.Fatal("rm did not release the clean folder")
	}
	if rec, _ := loadWorkspaceRecord("c1"); rec != nil {
		t.Fatalf("rm left the record: %+v", rec)
	}
}

func TestWorkspaceRmRefusesLeasedFolder(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	folder := rmRecord(t, "c1")
	rmUnit(t, f, workspaceUnit("c1"), "inactive")
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, rmFolders(folder, `{"clean":true}`, true))

	err := workspaceRm(context.Background(), "c1", false)
	if err == nil || !strings.Contains(err.Error(), "leased by pid") {
		t.Fatalf("rm of a leased folder: %v, want a refusal", err)
	}
	if strings.Contains(strings.Join(stub.calls(), "\n"), "-op release") {
		t.Fatal("rm released a leased folder")
	}
}

func TestWorkspaceRmAbsentAndForeign(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	// No record: refused before the daemon or systemd is asked anything.
	if err := workspaceRm(context.Background(), "c1", false); err == nil || !strings.Contains(err.Error(), "does not exist") {
		t.Fatalf("rm of an absent container: %v", err)
	}
	// Another caller's record: refused, and nothing is released.
	folder := workspaceFolderID(os.Getuid()+1, "c1", "p")
	if err := saveWorkspaceRecord(&workspaceRecord{Name: "c1", UID: os.Getuid() + 1, Unit: workspaceUnit("c1"),
		Attachments: []workspaceAttachment{{Git: "p", Target: "/work", Folder: folder}}}); err != nil {
		t.Fatal(err)
	}
	stub := &daemonStub{}
	stub.start(t)
	if err := workspaceRm(context.Background(), "c1", true); err == nil || !strings.Contains(err.Error(), "belongs to uid") {
		t.Fatalf("rm of another caller's container: %v", err)
	}
	if len(stub.calls()) != 0 {
		t.Fatalf("rm of another caller's container asked the daemon: %v", stub.calls())
	}
}

func TestWorkspaceRmArgs(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	for _, c := range []struct {
		args []string
		ok   bool
	}{
		{[]string{"c1"}, true},
		{[]string{"--discard", "c1"}, true},
		{[]string{"c1", "--discard"}, true},
		{[]string{}, false},
		{[]string{"c1", "c2"}, false},
		{[]string{"--force", "c1"}, false},
	} {
		err := workspaceRmArgs(context.Background(), c.args)
		// The names above have no record in the fixture's state, so a
		// well-formed call fails there ("does not exist") and a malformed one
		// with a usage error before the record is looked up.
		switch {
		case c.ok:
			if err == nil || !strings.Contains(err.Error(), "does not exist") {
				t.Errorf("rm %v: %v, want the record lookup to be the first failure", c.args, err)
			}
		default:
			if err == nil || strings.Contains(err.Error(), "does not exist") {
				t.Errorf("rm %v: %v, want a usage error", c.args, err)
			}
		}
	}
}
