package engine

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// testdataPath is a path below the tests' own directory, tests/engine/testdata:
// the recorded fixtures and goldens live outside the production tree (owner
// decision, R3), and this helper keeps the location in one place. Relative to
// the package directory, where `go test` runs.
func testdataPath(elem ...string) string {
	return filepath.Join(append([]string{"..", "..", "tests", "engine", "testdata"}, elem...)...)
}

// The container records and the cache registry of the `workspace` command,
// and `ps`. What the Python client wrote and printed before it was removed is
// recorded under testdata (records, `ps` rows, the folder id, the registry
// document), so every case here runs against those bytes: the goldens hold the
// old files' content, not a description of it.

// workspaceFixture is one caller's state and runtime directories, and a
// systemctl for its PATH: the units below are INACTIVE, FAILED or ACTIVE there,
// one is unknown, and the fixture records the calls it is given, so each case
// asserts against one scripted manager's replies (no user manager answers in a
// Go test).
type workspaceFixture struct {
	t       *testing.T
	home    string
	env     []string
	logFile string
}

const fixtureSystemctl = `#!/bin/sh
# The test's systemctl: the units of a scripted user manager, and its log.
# verb is the first word after the manager's own --user; the unit is the last.
verb=; rest=
for a in "$@"; do
  [ "$a" = "--user" ] && continue
  if [ -z "$verb" ]; then verb=$a; else rest=$a; fi
done
units_file=$0.units
if [ ! -f "$units_file" ]; then
  printf '%s\n' 'overlayfs-workspace-c1.service active' 'overlayfs-workspace-c2.service failed' > "$units_file"
fi
printf '%s %s\n' "$verb" "$rest" >> "$0.log"
if [ "$verb" = stop ]; then
  printf '%s inactive\n' "$rest" >> "$units_file"
fi
if [ "$verb" = stop ] || [ "$verb" = reset-failed ]; then
  exit 0
fi
state=$(awk -v u="$rest" '$1 == u { s = $2 } END { print s }' "$units_file")
case $state in
active)   printf 'ActiveState=active\nSubState=running\nMainPID=4242\nResult=success\nExecMainStatus=0\nLoadState=loaded\n' ;;
failed)   printf 'ActiveState=failed\nSubState=dead\nMainPID=0\nResult=exit-code\nExecMainStatus=1\nLoadState=loaded\n' ;;
inactive) printf 'ActiveState=inactive\nSubState=dead\nMainPID=0\nResult=success\nExecMainStatus=0\nLoadState=loaded\n' ;;
*)        printf 'LoadState=not-found\n' ;;
esac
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
	// The control socket points nowhere by default: a test that forgets to start
	// its stub must fail to connect, never reach a daemon of the machine it runs
	// on (the stub's start overrides this variable).
	return &workspaceFixture{t: t, home: home, logFile: logFile,
		env: []string{"XDG_STATE_HOME=" + filepath.Join(home, "state"), "XDG_RUNTIME_DIR=" + filepath.Join(home, "run"),
			"BUILD_SNAPSHOTTER_CONTROL=" + filepath.Join(home, "no-daemon.sock"),
			"PATH=" + bin + ":" + os.Getenv("PATH")}}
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

// golden reads one recorded file of testdata: a record the Python client
// wrote, the `ps` rows it printed for those records, its folder id and its
// registry document, recorded before it was removed.
func golden(t *testing.T, name string) string {
	t.Helper()
	data, err := os.ReadFile(testdataPath(name))
	if err != nil {
		t.Fatal(err)
	}
	return string(data)
}

// writeRecords places the recorded records in the state directory: c1 (one
// git base and one cache), c2 (no attachments)
// and k1 (an attachment the record names, unknown to the scripted manager).
func (f *workspaceFixture) writeRecords() {
	f.t.Helper()
	dir, err := workspaceStateDir()
	if err != nil {
		f.t.Fatal(err)
	}
	for _, name := range []string{"c1", "c2", "k1"} {
		if err := os.WriteFile(filepath.Join(dir, name+".json"), []byte(golden(f.t, name+".json")), 0600); err != nil {
			f.t.Fatal(err)
		}
	}
}

// wantPs is the recorded `ps` for those records under the scripted manager:
// c1 active, c2 failed, k1 unknown to systemd (down).
func (f *workspaceFixture) wantPs() string { return golden(f.t, "ps.golden") }

// TestWorkspacePsGolden: the rows for the recorded records are the recorded
// rows (testdata/ps.golden), which the Python client printed for them.
func TestWorkspacePsGolden(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	f.writeRecords()
	got, err := workspacePsString(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if want := f.wantPs(); got != want {
		t.Fatalf("ps printed\n%q\nwant\n%q", got, want)
	}
}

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
}

// TestWorkspaceRecordGoldenRoundTrip: the recorded native document is read
// with every scalar as its text, and after this code writes the record again
// the rows are still the recorded ones.
func TestWorkspaceRecordGoldenRoundTrip(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	f.writeRecords()
	rec, err := loadWorkspaceRecord("c1")
	if err != nil || rec == nil {
		t.Fatalf("record: %v %v", rec, err)
	}
	if rec.Unit != "overlayfs-workspace-c1.service" || len(rec.Attachments) != 1 || len(rec.Caches) != 1 {
		t.Fatalf("record %+v", rec)
	}
	var native map[string]any
	if err := json.Unmarshal(rec.Native, &native); err != nil {
		t.Fatal(err)
	}
	if home, ok := native["env"].(map[string]any)["HOME"].(string); !ok || home != "/tmp" {
		t.Fatalf("native env HOME = %v, want the recorded text /tmp", native["env"])
	}
	for _, name := range []string{"c1", "c2", "k1"} {
		r, err := loadWorkspaceRecord(name)
		if err != nil || r == nil {
			t.Fatalf("%s: %v %v", name, r, err)
		}
		if err := saveWorkspaceRecord(r); err != nil {
			t.Fatal(err)
		}
	}
	got, err := workspacePsString(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if want := f.wantPs(); got != want {
		t.Fatalf("ps after the Go save printed\n%q\nwant\n%q", got, want)
	}
}

// TestWorkspaceCacheRecordGolden: the registry file this code writes is the
// recorded document - the same keys and JSON shape, and the socket's device and
// inode in the placeholders the golden leaves for them.
func TestWorkspaceCacheRecordGolden(t *testing.T) {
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

	path, err := workspaceCachePath("redis")
	if err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]json.RawMessage{}
	if err := json.Unmarshal([]byte(golden(t, "cache-record.golden")), &want); err != nil {
		t.Fatalf("the golden: %v", err)
	}
	got := map[string]json.RawMessage{}
	if err := json.Unmarshal(data, &got); err != nil {
		t.Fatalf("the registry file %q: %v", data, err)
	}
	for key := range want {
		if _, ok := got[key]; !ok {
			t.Fatalf("the registry file %q has no %q", data, key)
		}
	}
	if len(got) != len(want) {
		t.Fatalf("the registry file %q has %d keys, the recorded document %d", data, len(got), len(want))
	}
	var rec workspaceCacheRecord
	if err := json.Unmarshal(data, &rec); err != nil {
		t.Fatal(err)
	}
	var st unix.Stat_t
	if err := unix.Stat(sock, &st); err != nil {
		t.Fatal(err)
	}
	if rec.Name != "redis" || rec.Socket != sock || rec.Inode != [2]uint64{st.Dev, st.Ino} {
		t.Fatalf("registry %+v, want redis %s [%d %d]", rec, sock, st.Dev, st.Ino)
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

// TestWorkspaceCacheRegistryCases: the registry's edge cases besides the
// ones above - a hard link and a symlink to the control socket, a
// name that is too long, a socket reached through a symlink (recorded
// resolved), a recorded socket swapped for a link to the control socket, and
// the control socket list itself with and without the configured one.
func TestWorkspaceCacheRegistryCases(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	dir := t.TempDir()
	control := filepath.Join(dir, "control.sock")
	l, err := net.Listen("unix", control)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	sock := filepath.Join(dir, "cache.sock")
	l2, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()

	t.Setenv(controlEnv, control)
	if got := workspaceControlSockets(); len(got) != 2 || got[0] != control || got[1] != defaultControl {
		t.Fatalf("control sockets %v", got)
	}
	if err := unix.Link(control, filepath.Join(dir, "hard.sock")); err != nil {
		t.Fatal(err)
	}
	if err := workspaceCacheCreate("c1", filepath.Join(dir, "hard.sock")); err == nil || !strings.Contains(err.Error(), "control socket") {
		t.Fatalf("hard link to the control socket: %v", err)
	}
	if err := workspaceCacheCreate("c2", filepath.Join(dir, "absent", "x.sock")); err == nil || !strings.Contains(err.Error(), "unavailable") {
		t.Fatalf("absent socket: %v", err)
	}
	if err := workspaceCacheCreate(strings.Repeat("c", 49), sock); err == nil || !strings.Contains(err.Error(), "must match") {
		t.Fatalf("long name: %v", err)
	}
	// A symlink to an ordinary socket is recorded resolved.
	link := filepath.Join(dir, "link.sock")
	if err := os.Symlink(sock, link); err != nil {
		t.Fatal(err)
	}
	if err := workspaceCacheCreate("linked", link); err != nil {
		t.Fatal(err)
	}
	path, err := workspaceCachePath("linked")
	if err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var rec workspaceCacheRecord
	if err := json.Unmarshal(data, &rec); err != nil {
		t.Fatal(err)
	}
	if rec.Socket != sock {
		t.Fatalf("a symlinked socket was recorded as %q, want the resolved %q", rec.Socket, sock)
	}
	// The configured control socket is refused under the default as well when
	// the environment names it; with no environment the list is the default.
	t.Setenv(controlEnv, "")
	if got := workspaceControlSockets(); len(got) != 1 || got[0] != defaultControl {
		t.Fatalf("control sockets without the environment %v", got)
	}

	// A recorded socket whose path now names a link to the control socket is
	// refused when the container uses it.
	t.Setenv(controlEnv, control)
	swap := filepath.Join(dir, "swap.sock")
	l3, err := net.Listen("unix", swap)
	if err != nil {
		t.Fatal(err)
	}
	defer l3.Close()
	if err := workspaceCacheCreate("swap", swap); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(swap); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(control, swap); err != nil {
		t.Fatal(err)
	}
	if _, err := workspaceCacheSocket("swap", "test"); err == nil || !strings.Contains(err.Error(), "control socket") {
		t.Fatalf("swapped-to-control socket: %v", err)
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
	f.setenv()
	f.writeRecords()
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
	f.setenv()
	f.writeRecords()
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
	// A second open and flock of the same file, as a second up/down takes it:
	// flock locks belong to the open file description, so this must be refused
	// even from one process.
	dir, err := workspaceStateDir()
	if err != nil {
		t.Fatal(err)
	}
	fd, err := unix.Open(filepath.Join(dir, "c1.lock"), unix.O_RDWR|unix.O_CLOEXEC, 0600)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(fd)
	if err := unix.Flock(fd, unix.LOCK_EX|unix.LOCK_NB); err != unix.EWOULDBLOCK {
		t.Fatalf("the lock is not exclusive: flock returned %v", err)
	}
}

func TestWorkspaceFolderID(t *testing.T) {
	want := strings.TrimSpace(golden(t, "folder-id.golden"))
	if id := workspaceFolderID(4242, "c1", "p"); id != want {
		t.Fatalf("folder id %q, the recorded Python client id %q", id, want)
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
