package engine

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// TestWorkspaceVolumeCreateRefusals: what `workspace volume create` refuses
// before it touches the service (deploy/workspace.py:cmd_volume_create), with
// the phrases the acceptance matches.
func TestWorkspaceVolumeCreateRefusals(t *testing.T) {
	dir := t.TempDir()
	notDir := filepath.Join(dir, "file")
	if err := os.WriteFile(notDir, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		name   string
		root   string
		args   []string
		phrase string
	}{
		{"no-args", dir, nil, "volume create takes NAME DIRECTORY"},
		{"one-arg", dir, []string{"v"}, "volume create takes NAME DIRECTORY"},
		{"name", dir, []string{"Bad", dir}, "volume name \"Bad\" must match"},
		{"root", "", []string{"v", dir}, "needs the volume root"},
		{"directory", dir, []string{"v", filepath.Join(dir, "absent")}, "is not a directory"},
		{"file", dir, []string{"v", notDir}, "is not a directory"},
	}
	for _, c := range cases {
		err := workspaceVolumeCreate(context.Background(), c.root, c.args)
		var use usageError
		if !errors.As(err, &use) || !strings.Contains(err.Error(), c.phrase) {
			t.Errorf("%s: %v, want usage refusal naming %q", c.name, err, c.phrase)
		}
	}
	// The name rule is the workspace's (workspaceName, workspace.go, the
	// script's VOLUME): lower case, digits, '-'.
	for _, name := range []string{"hello", "v-1", "a"} {
		if !workspaceName.MatchString(name) {
			t.Errorf("%q refused", name)
		}
	}
	for _, name := range []string{"Hello", "-v", strings.Repeat("a", 65)} {
		if workspaceName.MatchString(name) {
			t.Errorf("%q accepted", name)
		}
	}
}

// TestWorkspaceVolumeMain: the command form and the option, as
// workspaceCommand hands them over (the full argument slice). --volume-root
// stands among NAME and DIRECTORY: the form the document and the examples
// write (`volume create --volume-root DIR NAME DIRECTORY`). The directory
// check runs after the flags, so a bad DIRECTORY is the refusal seen.
func TestWorkspaceVolumeMain(t *testing.T) {
	var use usageError
	for _, args := range [][]string{{"volume"}, {"volume", "create"}, {"volume", "ls", "extra"},
		{"volume", "rm"}, {"volume", "rm", "a", "b"},
		{"volume", "create", "v", "/x", "extra"}, {"volume", "create", "v", "--volume-root"}} {
		err := workspaceVolumeMain(context.Background(), args)
		if !errors.As(err, &use) {
			t.Errorf("%v: %v, want a usage refusal", args, err)
		}
	}
	t.Setenv("WORKSPACE_VOLUME_ROOT", "")
	absent := filepath.Join(t.TempDir(), "absent")
	for _, form := range [][]string{
		{"volume", "create", "--volume-root", t.TempDir(), "v", absent},
		{"volume", "create", "v", absent, "--volume-root", t.TempDir()},
		{"volume", "create", "--volume-root=" + t.TempDir(), "v", absent},
	} {
		err := workspaceVolumeMain(context.Background(), form)
		if !errors.As(err, &use) || !strings.Contains(err.Error(), "is not a directory") {
			t.Errorf("%v: %v, want the DIRECTORY refusal", form, err)
		}
	}
}

// TestWorkspaceVolumeLs: every base the daemon lists, with how many of the
// caller's folders are attached to it (by the project each folder names).
func TestWorkspaceVolumeLs(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"project"}, "volb\nvola\nvolc")
	fa := workspaceFolderID(os.Getuid(), "c1", "vola")
	fb := workspaceFolderID(os.Getuid(), "c2", "vola")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[{"id":%q,"project":"vola"},{"id":%q,"project":"vola"}]}`, fa, fb))

	out, err := captureStdout(func() error { return workspaceVolumeLs(context.Background()) })
	if err != nil {
		t.Fatal(err)
	}
	want := "NAME\tATTACHMENTS\nvola\t2\nvolb\t0\nvolc\t0\n"
	if out != want {
		t.Fatalf("volume ls printed\n%q\nwant\n%q", out, want)
	}
}

// TestWorkspaceVolumeRmRefusesReferenced: a folder record of the base keeps it,
// and the refusal names the folder and the container that attaches it; nothing
// is sent to the daemon to remove anything.
func TestWorkspaceVolumeRmRefusesReferenced(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"project"}, "vola\nvolb")
	fid := workspaceFolderID(os.Getuid(), "c1", "vola")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[{"id":%q,"project":"vola"}]}`, fid))
	stub.want([]string{"down", "-purge"}, "must not run")
	if err := saveWorkspaceRecord(&workspaceRecord{Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		Attachments: []workspaceAttachment{{Volume: "vola", Target: "/a", Folder: fid}}}); err != nil {
		t.Fatal(err)
	}
	err := workspaceVolumeRm(context.Background(), "vola")
	if err == nil || !strings.Contains(err.Error(), "folder "+fid) || !strings.Contains(err.Error(), "container c1") ||
		!strings.Contains(err.Error(), "workspace rm") {
		t.Fatalf("volume rm of a referenced base: %v, want a refusal naming the folder, the container and rm", err)
	}
	for _, call := range stub.calls() {
		if strings.Contains(call, "down") {
			t.Fatalf("volume rm sent a removal for a referenced base: %v", stub.calls())
		}
	}
}

// TestWorkspaceVolumeRmRemoves: with no folder record left the base goes, by
// the daemon's own `down -project NAME -purge`.
func TestWorkspaceVolumeRmRemoves(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"project"}, "vola\nvolb")
	stub.want([]string{"-op", "ls"}, `{"folders":[]}`)
	stub.want([]string{"down", "-purge"}, "project vola is purged: 2 snapshots released, canonical repository deleted")

	out, err := captureStdout(func() error { return workspaceVolumeRm(context.Background(), "vola") })
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "volume vola removed") || !strings.Contains(out, "2 snapshots released") {
		t.Fatalf("volume rm printed %q", out)
	}
	sent := strings.Join(stub.calls(), "\n")
	if !strings.Contains(sent, "down -project vola -purge") {
		t.Fatalf("volume rm did not send the purge; the daemon was asked:\n%s", sent)
	}
}

// TestWorkspaceVolumeRmAbsent: a name the daemon does not list is refused
// before anything is asked about folders or removal.
func TestWorkspaceVolumeRmAbsent(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"project"}, "volb")
	err := workspaceVolumeRm(context.Background(), "vola")
	if err == nil || !strings.Contains(err.Error(), "does not exist") {
		t.Fatalf("volume rm of an absent base: %v", err)
	}
	for _, call := range stub.calls() {
		if strings.Contains(call, "-op") || strings.Contains(call, "down") {
			t.Fatalf("volume rm of an absent base asked more than the list: %v", stub.calls())
		}
	}
}

// TestWorkspaceVolumeCreateSendsTheFile: `volume create` writes the project
// file the service's `up` reads -- version 1, the volume as project, <root>/NAME
// as path -- and hands it to the client's `up --source DIR` on descriptor 3
// (clientUp, project.go, run in DIRECTORY). The file is read here as it goes
// over the control socket, and it is gone once the command returns.
func TestWorkspaceVolumeCreateSendsTheFile(t *testing.T) {
	if _, err := exec.LookPath("git"); err != nil {
		t.Skip("git is not installed")
	}
	dir := t.TempDir()
	root := filepath.Join(dir, "volumes")
	src := filepath.Join(dir, "repo")
	for _, d := range []string{root, src} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	git := func(args ...string) {
		t.Helper()
		cmd := exec.Command("git", append([]string{"-C", src}, args...)...)
		cmd.Env = append(os.Environ(), "GIT_AUTHOR_NAME=t", "GIT_AUTHOR_EMAIL=t@t", "GIT_COMMITTER_NAME=t", "GIT_COMMITTER_EMAIL=t@t")
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v: %s", args, err, out)
		}
	}
	git("init", "-q", "-b", "main")
	git("commit", "-q", "--allow-empty", "-m", "k")

	control := filepath.Join(dir, "control.sock")
	l, err := net.Listen("unix", control)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	type seen struct {
		argv []string
		file string
	}
	reply := make(chan seen, 1)
	go func() {
		conn, err := l.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		// The descriptors arrive with the request (SCM_RIGHTS). The service's
		// daemon closes the file descriptor its copy took from the message, and
		// this process's open descriptor goes at the end of clientUp; neither
		// can run while this syscall does, so the file is read here.
		runtime.LockOSThread()
		buf := make([]byte, 64<<10)
		oob := make([]byte, 4096)
		n, oobn, _, _, err := conn.(*net.UnixConn).ReadMsgUnix(buf, oob)
		runtime.UnlockOSThread()
		if err != nil {
			return
		}
		var s seen
		var req struct {
			Argv []string `json:"argv"`
		}
		_ = json.Unmarshal(buf[:n], &req)
		s.argv = req.Argv
		var fds []int
		if msgs, err := unix.ParseSocketControlMessage(oob[:oobn]); err == nil {
			for _, m := range msgs {
				if rights, err := unix.ParseUnixRights(&m); err == nil {
					fds = append(fds, rights...)
				}
			}
		}
		if len(fds) > 3 {
			// STDIN, STDOUT, STDERR, then the project file (fd 3 of the request).
			f := os.NewFile(uintptr(fds[3]), "project-file")
			data := make([]byte, 64<<10)
			if n, rerr := unix.Read(fds[3], data); rerr == nil {
				s.file = string(data[:n])
			}
			f.Close()
		}
		for _, fd := range fds {
			unix.Close(fd)
		}
		_, _ = conn.Write([]byte(`{"exit":0,"request":"t"}` + "\n"))
		reply <- s
	}()
	t.Setenv("XDG_RUNTIME_DIR", dir)
	t.Setenv("BUILD_SNAPSHOTTER_CONTROL", control)
	if err := workspaceVolumeCreate(context.Background(), root, []string{"v", src}); err != nil {
		t.Fatalf("volume create: %v", err)
	}
	var s seen
	select {
	case s = <-reply:
	case <-time.After(5 * time.Second):
		t.Fatal("volume create sent no request")
	}
	if len(s.argv) < 3 || s.argv[0] != "up" || s.argv[1] != "-file-fd" || s.argv[2] != "3" {
		t.Fatalf("volume create sent %v, want `up -file-fd 3 --source DIR`", s.argv)
	}
	want := "version: 1\nproject: v\npath: " + root + "/v\n"
	if s.file != want {
		t.Fatalf("the request carried %q, want %q", s.file, want)
	}
	// The command removes its temporary file when it returns.
	entries, err := os.ReadDir(filepath.Join(dir, "overlayfs-workspace"))
	if err != nil || len(entries) != 0 {
		t.Fatalf("the temporary project file was left behind: %v %v", entries, err)
	}
}
