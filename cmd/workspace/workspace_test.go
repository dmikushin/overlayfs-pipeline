package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// S1 of the Workspace port (W1 workspace-spec): the container records and the
// cache registry deploy/workspace.py writes are the Go code's, and `ps` prints
// the Python tool's rows for them. The fixture records are written by the
// Python tool itself, and the Python tool reads back what the Go code wrote.

// workspaceFixture is one caller's state and runtime directories, and a
// systemctl for its PATH: the units below are INACTIVE, FAILED or ACTIVE there,
// one is unknown, and the fixture records the calls it is given, so the Go code
// and the Python tool can be compared on the same scripted replies (no user
// manager answers in a Go test).
type workspaceFixture struct {
	t       *testing.T
	home    string
	env     []string
	logFile string
}

const fixtureSystemctl = "#!/usr/bin/python3\n" + `
# The test's systemctl: the units of a scripted user manager, and its log.
import os, sys
# verb: the first word after the manager's own --user.
argv = [a for a in sys.argv[1:] if a != "--user"]
verb, rest = argv[0], argv[1:]
units_file = sys.argv[0] + ".units"
try:
    with open(units_file) as f:
        units = {k: v for k, v in (line.split() for line in f)}
except FileNotFoundError:
    units = {"overlayfs-workspace-c1.service": "active", "overlayfs-workspace-c2.service": "failed"}
if verb == "stop":
    units[rest[-1]] = "inactive"
with open(units_file, "w") as f:
    f.writelines("%s %s\n" % kv for kv in units.items())
with open(sys.argv[0] + ".log", "a") as log:
    log.write(" ".join(sys.argv[1:]) + "\n")
if verb in ("reset-failed", "stop"):
    sys.exit(0)
# --user is the manager's own argument; the unit is the command line's last word.
unit = rest[-1]
state = units.get(unit)
if state is None:
    print("LoadState=not-found")
else:
    print("ActiveState=%s\nSubState=%s\nMainPID=%s\nResult=success\nExecMainStatus=0\nLoadState=loaded"
          % (state, "dead" if state == "inactive" else "running", "0" if state == "inactive" else "4242"))
`

func newWorkspaceFixture(t *testing.T) *workspaceFixture {
	t.Helper()
	home := t.TempDir()
	bin := filepath.Join(home, "bin")
	if err := os.MkdirAll(bin, 0700); err != nil {
		t.Fatal(err)
	}
	script := filepath.Join(bin, "systemctl")
	logFile := script + ".log"
	if err := os.WriteFile(script, []byte(fixtureSystemctl), 0700); err != nil {
		t.Fatal(err)
	}
	return &workspaceFixture{t: t, home: home, logFile: logFile,
		env: []string{"XDG_STATE_HOME=" + filepath.Join(home, "state"), "XDG_RUNTIME_DIR=" + filepath.Join(home, "run"), "PATH=" + bin + ":" + os.Getenv("PATH")}}
}

func (f *workspaceFixture) setenv() {
	f.t.Helper()
	// os.Exit-free t.Setenv cannot be called after a parallel test starts;
	// these tests are sequential, and each fixture's PATH is its own.
	for _, kv := range f.env {
		k, v, _ := strings.Cut(kv, "=")
		f.t.Setenv(k, v)
	}
}

// systemctlLog of the fixture: what the scripted manager was given.
func (f *workspaceFixture) calls() string {
	data, _ := os.ReadFile(f.logFile)
	return string(data)
}

// writeRecords writes the two fixture records with deploy/workspace.py's own
// load_container and save_record; a container file it does not take (no yaml)
// or no python3 skips the test.
func (f *workspaceFixture) writeRecords() (container string) {
	f.t.Helper()
	container = filepath.Join(f.home, "c1.yml")
	if err := os.WriteFile(container, []byte(`command: ["/bin/true"]
env:
  HOME: "/tmp"
volumes:
  - name: p
    target: /work
caches:
  - name: redis
    target: /run/redis
`), 0600); err != nil {
		f.t.Fatal(err)
	}
	const script = `
import importlib.util, os, sys
spec = importlib.util.spec_from_file_location("workspace", sys.argv[1])
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)
doc, attachments, caches = w.load_container(sys.argv[2])
for a in attachments:
    a["folder"] = w.folder_id("c1", a["volume"])
for c in caches:
    c["socket"] = "/srv/cache.sock"
w.save_record({"name": "c1", "uid": os.getuid(), "unit": w.unit_of("c1"),
               "native": doc, "attachments": attachments, "caches": caches})
w.save_record({"name": "k1", "uid": os.getuid(), "unit": w.unit_of("k1"),
               "native": {"command": ["true"]}, "attachments": [], "caches": []})
`
	cmd := exec.Command("python3", "-c", script, workspacePython(f.t), container)
	cmd.Env = append(os.Environ(), f.env...)
	if out, err := cmd.CombinedOutput(); err != nil {
		f.t.Skipf("deploy/workspace.py does not write the fixture records (%v): %s", err, out)
	}
	return container
}

// pythonWorkspace runs deploy/workspace.py ARGS under the fixture.
func (f *workspaceFixture) pythonWorkspace(args ...string) string {
	f.t.Helper()
	cmd := exec.Command("python3", append([]string{workspacePython(f.t)}, args...)...)
	cmd.Env = append(os.Environ(), f.env...)
	out, err := cmd.CombinedOutput()
	if err != nil {
		f.t.Fatalf("deploy/workspace.py %v: %v: %s", args, err, out)
	}
	return string(out)
}

// workspacePython is deploy/workspace.py in this tree.
func workspacePython(t *testing.T) string {
	t.Helper()
	p, err := filepath.Abs(filepath.Join("..", "..", "deploy", "workspace.py"))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(p); err != nil {
		t.Skipf("deploy/workspace.py: %v", err)
	}
	if _, err := exec.LookPath("python3"); err != nil {
		t.Skip("python3 not found")
	}
	return p
}

// wantPs is the Python tool's `ps` for the fixture records under the scripted
// manager: c1 active, c2 failed, k1 unknown to systemd (down).
func (f *workspaceFixture) wantPs() string {
	folder := workspaceFolderID(os.Getuid(), "c1", "p")
	if got, err := pythonFolderID(os.Getuid(), "c1", "p"); err == nil && got != folder {
		f.t.Fatalf("the Go folder id %s is not the Python tool's %s", folder, got)
	}
	return "NAME\tSTATE\tVOLUMES\tCACHES\n" +
		"c1\tactive\tp:/work=" + folder + "\tredis:/run/redis\n" +
		"c2\tfailed\t\t-\n" +
		"k1\tdown\tp:/x=w1\t-\n"
}

func pythonFolderID(uid int, name, volume string) (string, error) {
	out, err := exec.Command("python3", "-c", `import hashlib, sys
print("w" + hashlib.sha256(("%d\0%s\0%s" % (int(sys.argv[1]), sys.argv[2], sys.argv[3])).encode()).hexdigest()[:20])`,
		fmt.Sprint(uid), name, volume).Output()
	return strings.TrimSpace(string(out)), err
}

func TestWorkspacePsOnPythonRecords(t *testing.T) {
	f := newWorkspaceFixture(t)
	// The Python tool's ps reads rec["caches"] as a list: a record that names
	// no cache writes [] (this code writes [] too).
	f.writeRecords()
	f.setenv()
	if err := saveWorkspaceRecord(&workspaceRecord{Name: "c2", UID: os.Getuid(), Unit: workspaceUnit("c2"),
		Attachments: []workspaceAttachment{}, Caches: []workspaceCache{}}); err != nil {
		t.Fatal(err)
	}
	if err := saveWorkspaceRecord(&workspaceRecord{Name: "k1", UID: os.Getuid(), Unit: workspaceUnit("k1"),
		Attachments: []workspaceAttachment{{Volume: "p", Target: "/x", Folder: "w1"}}, Caches: []workspaceCache{}}); err != nil {
		t.Fatal(err)
	}
	want := f.wantPs()
	got, err := workspacePsString(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if got != want {
		t.Fatalf("Go ps printed\n%q\nwant\n%q", got, want)
	}
	if py := f.pythonWorkspace("ps"); py != want {
		t.Fatalf("deploy/workspace.py ps printed\n%q\nwant\n%q", py, want)
	}
}

// TestWorkspaceRecordRoundTrip: the native document is read as the Python tool
// holds it (scalars as the text of the file), and a Go save leaves a record the
// Python tool reads with the same rows.
// TestWorkspaceSweepRecordTemps: a save killed between its temporary and its
// rename leaves ".<name>.json-<digits>" in the record's directory, which the
// service's sweepAtomicTemps does not cover; the next save of any record
// removes it, so the leak does not accumulate. A temporary younger than
// atomicTempAge (a save in flight) and every other name stay.
func TestWorkspaceSweepRecordTemps(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	dir, err := workspaceStateDir()
	if err != nil {
		t.Fatal(err)
	}
	plant := func(name string, age time.Duration) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte("x"), 0600); err != nil {
			t.Fatal(err)
		}
		old := time.Now().Add(-age)
		if err := os.Chtimes(p, old, old); err != nil {
			t.Fatal(err)
		}
		return p
	}
	stale := plant(".c1.json-123456", 2*atomicTempAge)
	young := plant(".c2.json-654321", atomicTempAge/2)
	other := plant(".c1.json-x", 2*atomicTempAge)
	record := plant("c1.json", 2*atomicTempAge)
	if err := saveWorkspaceRecord(&workspaceRecord{Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		Attachments: []workspaceAttachment{}, Caches: []workspaceCache{}}); err != nil {
		t.Fatal(err)
	}
	for _, gone := range []string{stale} {
		if _, err := os.Stat(gone); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("%s: still there after the save (%v)", gone, err)
		}
	}
	for _, kept := range []string{young, other, record} {
		if _, err := os.Stat(kept); err != nil {
			t.Fatalf("%s: removed (%v)", kept, err)
		}
	}
	if rec, err := loadWorkspaceRecord("c1"); err != nil || rec == nil || rec.Name != "c1" {
		t.Fatalf("record after the save: %v %v", rec, err)
	}
}

func TestWorkspaceRecordRoundTrip(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.writeRecords()
	f.setenv()
	rec, err := loadWorkspaceRecord("c1")
	if err != nil || rec == nil {
		t.Fatalf("record: %v %v", rec, err)
	}
	if rec.UID != os.Getuid() || rec.Unit != "overlayfs-workspace-c1.service" || len(rec.Attachments) != 1 || len(rec.Caches) != 1 {
		t.Fatalf("record %+v", rec)
	}
	var native map[string]any
	if err := json.Unmarshal(rec.Native, &native); err != nil {
		t.Fatal(err)
	}
	if home, ok := native["env"].(map[string]any)["HOME"].(string); !ok || home != "/tmp" {
		t.Fatalf("native env HOME = %v, want the file's text /tmp", native["env"])
	}
	if err := saveWorkspaceRecord(rec); err != nil {
		t.Fatal(err)
	}
	want := "NAME\tSTATE\tVOLUMES\tCACHES\n" +
		"c1\tactive\tp:/work=" + rec.Attachments[0].Folder + "\tredis:/run/redis\n" +
		"k1\tdown\t\t-\n"
	if py := f.pythonWorkspace("ps"); py != want {
		t.Fatalf("deploy/workspace.py ps after the Go save:\n%q\nwant\n%q", py, want)
	}
}

func TestWorkspaceCacheRegistryReadByPython(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	sock := filepath.Join(f.home, "cache.sock")
	l, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	before := strings.Count(f.calls(), "show")
	if err := workspaceCacheCreate("redis", sock); err != nil {
		t.Fatal(err)
	}
	if got, err := workspaceCacheSocket("redis", "test"); err != nil || got != sock {
		t.Fatalf("cache socket %q: %v", got, err)
	}
	// cache create and cache rm ask systemd nothing.
	if after := strings.Count(f.calls(), "show"); after != before {
		t.Fatalf("cache commands asked systemd %d times", after-before)
	}
	const script = `
import importlib.util, sys
spec = importlib.util.spec_from_file_location("workspace", sys.argv[1])
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)
print(w.cache_socket("redis", "test"))
`
	cmd := exec.Command("python3", "-c", script, workspacePython(t))
	cmd.Env = append(os.Environ(), f.env...)
	out, err := cmd.Output()
	if err != nil {
		t.Fatalf("deploy/workspace.py cache_socket: %v", err)
	}
	if strings.TrimSpace(string(out)) != sock {
		t.Fatalf("deploy/workspace.py read %q, the Go code wrote %q", out, sock)
	}
	if err := workspaceCacheCreate("redis", sock); err == nil || !strings.Contains(err.Error(), "already exists") {
		t.Fatalf("second create: %v, want already exists", err)
	}
	if err := workspaceCacheRm("redis"); err != nil {
		t.Fatal(err)
	}
	if err := workspaceCacheRm("redis"); err == nil || !strings.Contains(err.Error(), "does not exist") {
		t.Fatalf("second rm: %v, want does not exist", err)
	}
}

func TestWorkspaceCacheRefusesControlSocket(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	dir := t.TempDir()
	control := filepath.Join(dir, "control.sock")
	l, err := net.Listen("unix", control)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	t.Setenv(controlEnv, control)
	link := filepath.Join(dir, "alias.sock")
	if err := os.Symlink(control, link); err != nil {
		t.Fatal(err)
	}
	plain := filepath.Join(dir, "plain")
	if err := os.WriteFile(plain, nil, 0600); err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct{ name, sock, want string }{
		{"redis", control, "control socket"},
		{"redis", dir + "/./control.sock", "control socket"},
		{"redis", link, "control socket"},
		{"redis", plain, "not a Unix socket"},
		{"redis", filepath.Join(dir, "absent.sock"), "unavailable"},
		{"Redis", control, "must match"},
	} {
		err := workspaceCacheCreate(c.name, c.sock)
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("cache create %s %s: %v, want %q", c.name, c.sock, err, c.want)
		}
	}
}

func TestWorkspaceCacheSocketReplaced(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	sock := filepath.Join(f.home, "cache.sock")
	l, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	if err := workspaceCacheCreate("redis", sock); err != nil {
		t.Fatal(err)
	}
	// Another socket at the same path: the inode changed under the name.
	l.Close()
	os.Remove(sock)
	l2, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	if _, err := workspaceCacheSocket("redis", "test"); err == nil || !strings.Contains(err.Error(), "no longer the socket") {
		t.Fatalf("replaced socket: %v", err)
	}
}

// TestWorkspaceDown: down stops the unit (the scripted manager: stop, then
// show), confirms it exited and keeps the uppers; a container with no record
// is refused before systemd is asked anything.
func TestWorkspaceDown(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.writeRecords()
	f.setenv()
	folderStub(t)
	before := strings.Count(f.calls(), "show")
	if err := workspaceDown(context.Background(), "absent"); err == nil || !strings.Contains(err.Error(), "does not exist") {
		t.Fatalf("down of an absent container: %v", err)
	}
	if after := strings.Count(f.calls(), "show"); after != before {
		t.Fatal("down of an absent container asked systemd about units")
	}
	if err := workspaceDown(context.Background(), "c1"); err != nil {
		t.Fatal(err)
	}
	calls := f.calls()
	for _, want := range []string{"stop overlayfs-workspace-c1.service", "reset-failed overlayfs-workspace-c1.service"} {
		if !strings.Contains(calls, want) {
			t.Fatalf("down did not run %q; systemctl was given:\n%s", want, calls)
		}
	}
}

// TestWorkspaceDownHeld: a record held by another up/down is refused.
func TestWorkspaceDownHeld(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.writeRecords()
	f.setenv()
	folderStub(t)
	l, err := lockWorkspace("c1")
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	if err := workspaceDown(context.Background(), "c1"); err == nil || !strings.Contains(err.Error(), "another workspace up/down holds its lock") {
		t.Fatalf("down under a held lock: %v", err)
	}
	if strings.Contains(f.calls(), "stop") {
		t.Fatal("down stopped the unit under a lock it does not hold")
	}
}

func TestWorkspaceLockExcludes(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	l, err := lockWorkspace("c1")
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	// The same flock from another process, as a second up/down would take it.
	const script = `import fcntl, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o600)
try:
    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    print("free")
except BlockingIOError:
    print("held")
`
	dir := filepath.Join(f.home, "state", "overlayfs-pipeline", "workspaces")
	cmd := exec.Command("python3", "-c", script, filepath.Join(dir, "c1.lock"))
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatal(err, string(out))
	}
	if strings.TrimSpace(string(out)) != "held" {
		t.Fatalf("the lock is not exclusive: %s", out)
	}
}

func TestWorkspaceFolderID(t *testing.T) {
	got, err := pythonFolderID(4242, "c1", "p")
	if err != nil {
		t.Fatal(err)
	}
	if id := workspaceFolderID(4242, "c1", "p"); id != got {
		t.Fatalf("folder id %q, deploy/workspace.py's %q", id, got)
	}
	if !workspaceName.MatchString(workspaceFolderID(4242, "c1", "p")) {
		t.Fatal("the folder id does not match the folder id pattern")
	}
}

// folderStub answers the one request down sends, `folder -op ls -json`, with
// c1's folder, leased by a pid that has gone; it speaks the daemon's framing:
// the folders JSON to the request's own stdout descriptor (an inherited extra),
// then one controlReply line on the socket. The stub stands in for the daemon
// alone because a daemon of the test binary cannot run inside a Go test (its
// TestMain runs the tests for every argv); what down does with the reply is
// the subject.
func folderStub(t *testing.T) {
	t.Helper()
	dir := t.TempDir()
	control := filepath.Join(dir, "control.sock")
	l, err := net.Listen("unix", control)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { l.Close() })
	go func() {
		for {
			conn, err := l.Accept()
			if err != nil {
				return
			}
			serveStub(t, conn.(*net.UnixConn))
			conn.Close()
		}
	}()
	t.Setenv(controlEnv, control)
}

func serveStub(t *testing.T, conn *net.UnixConn) {
	data := make([]byte, 64<<10)
	oob := make([]byte, unix.CmsgSpace(4*4))
	n, oobn, _, _, err := conn.ReadMsgUnix(data, oob)
	if err != nil {
		t.Logf("stub: read: %v", err)
		return
	}
	var req struct{ Argv []string }
	if err := json.Unmarshal(data[:n], &req); err != nil {
		t.Logf("stub: request %q: %v", data[:n], err)
		return
	}
	msgs, err := unix.ParseSocketControlMessage(oob[:oobn])
	if err != nil || len(msgs) != 1 {
		t.Logf("stub: control message: %v", err)
		return
	}
	rights, err := unix.ParseUnixRights(&msgs[0])
	if err != nil || len(rights) < 2 {
		t.Logf("stub: rights: %v %v", rights, err)
		return
	}
	// rights: stdin, stdout, stderr (then request extras).
	folders := fmt.Sprintf("{\"folders\":[{\"id\":%q,\"lease\":{\"pid\":1,\"live\":false},\"mount\":\"/m\"}]}\n",
		workspaceFolderID(os.Getuid(), "c1", "p"))
	if _, err := unix.Write(rights[1], []byte(folders)); err != nil {
		t.Logf("stub: write folders: %v", err)
	}
	for _, fd := range rights {
		unix.Close(fd)
	}
	fmt.Fprintf(conn, "{\"exit\":0}\n")
}

// workspacePsString is workspacePs with its output captured.
func workspacePsString(ctx context.Context) (string, error) {
	return captureStdout(func() error { return workspacePs(ctx) })
}

// captureStdout runs F with os.Stdout redirected to a pipe and returns what it
// wrote.
func captureStdout(f func() error) (string, error) {
	r, w, err := os.Pipe()
	if err != nil {
		return "", err
	}
	saved := os.Stdout
	os.Stdout = w
	done := make(chan string, 1)
	go func() {
		var b strings.Builder
		buf := make([]byte, 4096)
		for {
			n, err := r.Read(buf)
			b.Write(buf[:n])
			if err != nil {
				break
			}
		}
		done <- b.String()
	}()
	ferr := f()
	w.Close()
	os.Stdout = saved
	out := <-done
	r.Close()
	return out, ferr
}
