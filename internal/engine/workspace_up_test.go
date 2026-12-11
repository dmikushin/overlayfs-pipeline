package engine

// S3 of the Workspace port (W1 workspace-spec): `up` reads the container file,
// validates the native document with `bwrap --check`, and only then reserves the
// record, the folders and the unit; the bridge binds the folders at their
// targets and runs the sandbox. The bwrap of the tests is a script, the daemon
// is the S1 fixture's stub, and the unit is the fixture's systemctl: nothing
// here needs a user manager, a service or a real sandbox.

import (
	"context"
	"encoding/json"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// ------------------------------------------------------------------ fixtures

// upFixture is one test's container file, a bwrap script, and the paths the
// script leaves its evidence in.
type upFixture struct {
	*workspaceFixture
	dir     string
	bwrap   string
	checked string // what the bwrap script's --check runs were given
	runs    string // what the bwrap script's runs were given
}

func newUpFixture(t *testing.T) *upFixture {
	t.Helper()
	f := &upFixture{workspaceFixture: newWorkspaceFixture(t)}
	f.dir = t.TempDir()
	f.bwrap = filepath.Join(f.dir, "bwrap")
	f.checked = filepath.Join(f.dir, "checked.log")
	f.runs = filepath.Join(f.dir, "runs.log")
	return f
}

// installBwrap writes the bwrap script: it records `--check FILE` (with the
// document's text) and every run, and exits with CHECK_EXIT or RUN_EXIT.
func (f *upFixture) installBwrap(checkExit, runExit int) {
	f.t.Helper()
	script := fmt.Sprintf(`#!/bin/sh
case "$1" in
--check)
  echo "--check $2" >> %q
  cat "$2" >> %q
  echo >> %q
  exit %d
  ;;
*)
  echo "run $1" >> %q
  exit %d
  ;;
esac
`, f.checked, f.checked, f.checked, checkExit, f.runs, runExit)
	if err := os.WriteFile(f.bwrap, []byte(script), 0700); err != nil {
		f.t.Fatal(err)
	}
}

// installUnit replaces systemd-run for one test: it records its argv and
// leaves the unit in STATE (the fixture's systemctl reports it; 4242 is its
// main pid for anything but inactive).
func (f *upFixture) installUnit(t *testing.T, state string) *[]string {
	t.Helper()
	var argv []string
	old := workspaceRunUnit
	workspaceRunUnit = func(ctx context.Context, unit, logPath string, env, args []string) (string, int, error) {
		// The real argv carries the unit as --unit=NAME and the environment
		// as -E pairs; only their content is compared here.
		argv = append([]string{}, append(append(append([]string{"--log=" + logPath}, env...), "--unit="+unit), args...)...)
		if err := os.WriteFile(filepath.Join(f.home, "bin", "systemctl.units"),
			[]byte(unit+" "+state+"\n"), 0644); err != nil {
			return "", 0, err
		}
		return "", 0, nil
	}
	t.Cleanup(func() { workspaceRunUnit = old })
	return &argv
}

// writeContainer writes FILE and returns its path.
func (f *upFixture) writeContainer(t *testing.T, text string) string {
	t.Helper()
	path := filepath.Join(f.dir, "c1.yml")
	if err := os.WriteFile(path, []byte(text), 0600); err != nil {
		t.Fatal(err)
	}
	return path
}

const upContainer = `options:
  - ro-bind: [/usr, /usr]
  - chdir: [/work]
gits:
  - name: p
    target: /work
command: [/bin/true]
`

// fakeBridge plays the unit's bridge for the handshake: a blocking open of the
// fifo (it appears once up has made it), a blocking read of the go-ahead, then
// READY. The read end stays open until the go-ahead has been read, so up's
// non-blocking open of the write end finds a reader.
func (f *upFixture) fakeBridge(t *testing.T, name string) {
	t.Helper()
	run, err := workspaceRuntimeDir()
	if err != nil {
		t.Fatal(err)
	}
	fifo := filepath.Join(run, name+".go")
	ready := filepath.Join(run, name+".ready")
	go func() {
		for i := 0; i < 4000; i++ {
			fd, err := unix.Open(fifo, unix.O_RDONLY, 0)
			if err != nil {
				time.Sleep(2 * time.Millisecond)
				continue
			}
			defer unix.Close(fd)
			buf := make([]byte, 16)
			n, _ := unix.Read(fd, buf)
			if n > 0 && strings.HasPrefix(string(buf[:n]), "go\n") {
				os.WriteFile(ready, []byte(fmt.Sprintf("%d\n", os.Getpid())), 0600)
			}
			return
		}
	}()
}

// fakeDyingBridge reads the go-ahead like the bridge does, then leaves the unit
// failed instead of reporting READY: the sandbox died at once.
func (f *upFixture) fakeDyingBridge(t *testing.T, name string, unitsFile string) {
	t.Helper()
	run, err := workspaceRuntimeDir()
	if err != nil {
		t.Fatal(err)
	}
	fifo := filepath.Join(run, name+".go")
	go func() {
		for i := 0; i < 4000; i++ {
			fd, err := unix.Open(fifo, unix.O_RDONLY, 0)
			if err != nil {
				time.Sleep(2 * time.Millisecond)
				continue
			}
			buf := make([]byte, 16)
			unix.Read(fd, buf)
			unix.Close(fd)
			os.WriteFile(unitsFile, []byte(workspaceUnit(name)+" failed\n"), 0644)
			return
		}
	}()
}

// ------------------------------------------------------------------ stub daemon

// daemonStub answers the folder requests up and the bridge send, in the
// daemon's framing, and records each request's argv.
type daemonStub struct {
	t       *testing.T
	replies map[string]string // a reply per request line, matched by "-op X"
	log     []string
}

func (d *daemonStub) start(t *testing.T) {
	t.Helper()
	d.t, d.replies = t, map[string]string{}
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
			d.serve(conn.(*net.UnixConn))
			conn.Close()
		}
	}()
	t.Setenv(controlEnv, control)
}

// want sets the reply for the requests whose argv contains ALL of the given
// words.
func (d *daemonStub) want(words []string, reply string) {
	d.replies[strings.Join(words, " ")] = reply
}

func (d *daemonStub) serve(conn *net.UnixConn) {
	data := make([]byte, 64<<10)
	oob := make([]byte, unix.CmsgSpace(4*4))
	n, oobn, _, _, err := conn.ReadMsgUnix(data, oob)
	if err != nil {
		return
	}
	var req struct{ Argv []string }
	if err := json.Unmarshal(data[:n], &req); err != nil {
		return
	}
	line := strings.Join(req.Argv, " ")
	d.log = append(d.log, line)
	msgs, err := unix.ParseSocketControlMessage(oob[:oobn])
	if err != nil || len(msgs) != 1 {
		return
	}
	rights, err := unix.ParseUnixRights(&msgs[0])
	if err != nil || len(rights) < 3 {
		return
	}
	// The reply of the most specific match wins, so "project" (the listing)
	// does not answer a "down -project" request that contains it.
	reply, best := "", -1
	for words, r := range d.replies {
		ok := true
		for _, w := range strings.Fields(words) {
			if !strings.Contains(line, w) {
				ok = false
				break
			}
		}
		if ok && len(strings.Fields(words)) > best {
			reply, best = r, len(strings.Fields(words))
		}
	}
	if reply != "" {
		unix.Write(rights[1], []byte(reply+"\n"))
	}
	for _, fd := range rights {
		unix.Close(fd)
	}
	fmt.Fprintf(conn, "{\"exit\":0}\n")
}

func (d *daemonStub) calls() []string { return d.log }

// ------------------------------------------------------------------ tests

func TestWorkspaceContainerParsing(t *testing.T) {
	dir := t.TempDir()
	write := func(name, text string) string {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
		return p
	}

	native, attachments, caches, err := loadWorkspaceContainer(write("ok.yml", upContainer+`caches:
  - name: redis
    target: /run/redis.sock
`))
	if err != nil {
		t.Fatal(err)
	}
	if len(attachments) != 1 || attachments[0].Git != "p" || attachments[0].Target != "/work" {
		t.Fatalf("attachments %+v", attachments)
	}
	if len(caches) != 1 || caches[0].Cache != "redis" || caches[0].Target != "/run/redis.sock" {
		t.Fatalf("caches %+v", caches)
	}
	var doc map[string]any
	if err := json.Unmarshal(native, &doc); err != nil {
		t.Fatal(err)
	}
	if _, has := doc["gits"]; has {
		t.Fatal("the native document still carries gits")
	}
	if _, has := doc["caches"]; has {
		t.Fatal("the native document still carries caches")
	}
	opts := doc["options"].([]any)
	if len(opts) != 2 || opts[0].(map[string]any)["ro-bind"] == nil || opts[1].(map[string]any)["chdir"] == nil {
		t.Fatalf("options lost their order or their text: %v", opts)
	}
	if cmd := doc["command"].([]any); len(cmd) != 1 || cmd[0] != "/bin/true" {
		t.Fatalf("command %v", cmd)
	}

	for _, c := range []struct{ name, text, want string }{
		{"notmap.yml", "- a\n- b\n", "container YAML must be a mapping"},
		{"anchor.yml", "options: &a [proc: [/proc]]\ncommand: [/bin/true]\n", "aliases, anchors and explicit tags"},
		{"tag.yml", "command: [!!str /bin/true]\n", "aliases, anchors and explicit tags"},
		{"dup.yml", "command: [/bin/true]\ncommand: [/bin/false]\n", "invalid or duplicate mapping key"},
		{"badname.yml", "gits: [{name: P, target: /a}]\ncommand: [/bin/true]\n", "invalid or repeated git name"},
		{"rep.yml", "gits: [{name: p, target: /a}, {name: p, target: /b}]\ncommand: [/bin/true]\n", "invalid or repeated git name"},
		{"rel.yml", "gits: [{name: p, target: a}]\ncommand: [/bin/true]\n", "canonical absolute path"},
		{"root.yml", "gits: [{name: p, target: /}]\ncommand: [/bin/true]\n", "canonical absolute path"},
		{"dot.yml", "gits: [{name: p, target: /a/./b}]\ncommand: [/bin/true]\n", "canonical absolute path"},
		{"keys.yml", "gits: [{name: p, target: /a, extra: x}]\ncommand: [/bin/true]\n", "exactly name and target"},
		{"overlap.yml", "gits: [{name: p, target: /a}]\ncaches: [{name: redis, target: /a/b}]\ncommand: [/bin/true]\n", "overlapping mount target"},
		{"notlist.yml", "gits: x\ncommand: [/bin/true]\n", "gits must be a list"},
		// O5: overlays: follows the same rules as gits:, and targets of the
		// two kinds and the caches share one set.
		{"ov-badname.yml", "overlays: [{name: O, target: /a}]\ncommand: [/bin/true]\n", "invalid or repeated overlay name"},
		{"ov-notmap.yml", "overlays: x\ncommand: [/bin/true]\n", "overlays must be a list"},
		{"ov-overlap-git.yml", "gits: [{name: p, target: /a}]\noverlays: [{name: o, target: /a/b}]\ncommand: [/bin/true]\n", "overlapping mount target"},
		{"ov-overlap-cache.yml", "overlays: [{name: o, target: /a}]\ncaches: [{name: redis, target: /a}]\ncommand: [/bin/true]\n", "overlapping mount target"},
	} {
		_, _, _, err := loadWorkspaceContainer(write(c.name, c.text))
		if err == nil || !strings.Contains(err.Error(), c.want) {
			t.Errorf("%s: %v, want %q", c.name, err, c.want)
		}
	}
}

// TestWorkspaceUpChecksBeforeReserving: a native document bwrap refuses is
// refused before the record exists, before any folder is asked for and before
// the unit starts.
func TestWorkspaceUpRefusesTheOldVolumesKey(t *testing.T) {
	// Owner ruling: no migration, so a document that still says `volumes:` is refused rather than silently
	// started with no git base.
	doc := filepath.Join(t.TempDir(), "old.yml")
	if err := os.WriteFile(doc, []byte("volumes: [{name: p, target: /a}]\ncommand: [/bin/true]\n"), 0600); err != nil {
		t.Fatal(err)
	}
	_, _, _, err := loadWorkspaceContainer(doc)
	if err == nil || !strings.Contains(err.Error(), "unknown key volumes; use gits") {
		t.Fatalf("want the stale-key refusal, got %v", err)
	}
}

func TestWorkspaceStartFailureCarriesTheUnitLog(t *testing.T) {
	// The unit appends its output to <runtime>/NAME.log (workspaceRunUnit), so journalctl holds nothing: a
	// start that died before READY must report what the unit said, not point at an empty journal.
	dir := t.TempDir()
	t.Setenv("XDG_RUNTIME_DIR", dir)
	t.Setenv("XDG_STATE_HOME", t.TempDir())
	path, err := workspaceLogPath("app")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("no record of this caller\n"), 0600); err != nil {
		t.Fatal(err)
	}
	saved := workspaceUnitShow
	workspaceUnitShow = func(context.Context, string) (map[string]string, error) {
		return map[string]string{"ActiveState": "inactive", "Result": "success", "MainPID": "0", "ExecMainStatus": "1"}, nil
	}
	defer func() { workspaceUnitShow = saved }()
	err = workspaceWaitReady(context.Background(), "app", "overlayfs-workspace-app.service", 4242,
		filepath.Join(dir, "ready-that-never-appears"))
	if err == nil || !strings.Contains(err.Error(), "no record of this caller") {
		t.Fatalf("want the unit's own line in the start failure, got %v", err)
	}
}

func TestWorkspaceUpChecksBeforeReserving(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	f.installBwrap(1, 0)
	var unitArgv []string
	f.installUnit(t, "active")
	stub := &daemonStub{}
	stub.start(t)

	file := f.writeContainer(t, upContainer)
	err := workspaceUp(context.Background(), workspaceUpOptions{file: file, name: "c1", bwrap: f.bwrap})
	if err == nil || !strings.Contains(err.Error(), "native configuration is refused") {
		t.Fatalf("up: %v, want the native refusal", err)
	}
	if rec, _ := loadWorkspaceRecord("c1"); rec != nil {
		t.Fatalf("a record was written for a refused document: %+v", rec)
	}
	if len(stub.calls()) != 0 {
		t.Fatalf("the daemon was asked %v before the native check passed", stub.calls())
	}
	if len(unitArgv) != 0 {
		t.Fatalf("a unit was started for a refused document: %v", unitArgv)
	}
	// The check saw the document with the Workspace keys taken out.
	checked, err := os.ReadFile(f.checked)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(checked), "gits") || strings.Contains(string(checked), "/work\n") {
		t.Fatalf("bwrap --check was given the Workspace keys:\n%s", checked)
	}
	if !strings.Contains(string(checked), "chdir") {
		t.Fatalf("bwrap --check was not given the native document:\n%s", checked)
	}
}

// TestWorkspaceUpReservesAndStarts: the record, the folder and the lease are
// made, the unit is started with the bridge, and up returns once the bridge
// reports READY.
func TestWorkspaceUpReservesAndStarts(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	f.installBwrap(0, 0)
	unitArgv := f.installUnit(t, "active")
	// The manager knows the unit as inactive before up starts it.
	if err := os.WriteFile(filepath.Join(f.home, "bin", "systemctl.units"),
		[]byte("overlayfs-workspace-c1.service inactive\n"), 0644); err != nil {
		t.Fatal(err)
	}
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, `{"folders":[]}`)
	stub.want([]string{"-op", "create"}, `{"id":"x"}`)
	stub.want([]string{"-op", "lease"}, `{"lease":{"idle_seconds":0}}`)
	f.fakeBridge(t, "c1")

	file := f.writeContainer(t, upContainer)
	out, err := captureStdout(func() error {
		return workspaceUp(context.Background(), workspaceUpOptions{file: file, name: "c1", bwrap: f.bwrap})
	})
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "container c1 is up (unit overlayfs-workspace-c1.service)") {
		t.Fatalf("up printed %q", out)
	}
	rec, err := loadWorkspaceRecord("c1")
	if err != nil || rec == nil {
		t.Fatalf("record: %v %v", rec, err)
	}
	want := workspaceFolderID(os.Getuid(), "c1", "p")
	if len(rec.Attachments) != 1 || rec.Attachments[0].Folder != want || rec.Attachments[0].Target != "/work" {
		t.Fatalf("record attachments %+v, want folder %s", rec.Attachments, want)
	}
	var calls []string
	for _, c := range stub.calls() {
		calls = append(calls, c)
	}
	joined := strings.Join(calls, "\n")
	for _, want := range []string{
		"-op create -project p -id " + want,
		"-op lease -id " + want + " -pid 4242 -label workspace:c1",
	} {
		if !strings.Contains(joined, want) {
			t.Fatalf("the daemon was not asked %q; it was asked:\n%s", want, joined)
		}
	}
	if len(*unitArgv) == 0 || !strings.Contains(strings.Join(*unitArgv, " "), "--unit=overlayfs-workspace-c1.service") {
		t.Fatalf("systemd-run was given %v", *unitArgv)
	}
	if !strings.Contains(strings.Join(*unitArgv, " "), "run-container --up-pid ") ||
		!strings.Contains(strings.Join(*unitArgv, " "), "--bwrap "+f.bwrap) {
		t.Fatalf("systemd-run was not given run-container: %v", *unitArgv)
	}
}

// TestWorkspaceUpUnwinds: a unit that dies right after its start leaves no
// record, no lease and no folder this attempt created.
func TestWorkspaceUpUnwinds(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	f.installBwrap(0, 0)
	f.installUnit(t, "active")
	unitsFile := filepath.Join(f.home, "bin", "systemctl.units")
	if err := os.WriteFile(unitsFile, []byte("overlayfs-workspace-c1.service inactive\n"), 0644); err != nil {
		t.Fatal(err)
	}
	stub := &daemonStub{}
	stub.start(t)
	stub.want([]string{"-op", "ls"}, `{"folders":[]}`)
	stub.want([]string{"-op", "create"}, `{"id":"x"}`)
	stub.want([]string{"-op", "lease"}, `{"lease":{"idle_seconds":0}}`)
	f.fakeDyingBridge(t, "c1", unitsFile)

	file := f.writeContainer(t, upContainer)
	err := workspaceUp(context.Background(), workspaceUpOptions{file: file, name: "c1", bwrap: f.bwrap})
	if err == nil || !strings.Contains(err.Error(), "failed to start") {
		t.Fatalf("up: %v, want a start failure", err)
	}
	if rec, _ := loadWorkspaceRecord("c1"); rec != nil {
		t.Fatalf("a failed start left a record: %+v", rec)
	}
	joined := strings.Join(stub.calls(), "\n")
	folder := workspaceFolderID(os.Getuid(), "c1", "p")
	// The lease was taken on the unit's main process before the start was
	// reported and is dropped by the unwind; the folder this attempt created
	// is released.
	if !strings.Contains(joined, "-op lease -id "+folder+" -pid 4242") {
		t.Fatalf("the lease was not taken before the failure:\n%s", joined)
	}
	if !strings.Contains(joined, "-op unlease -id "+folder) {
		t.Fatalf("the lease this attempt took was not dropped:\n%s", joined)
	}
	if !strings.Contains(joined, "-op release -id "+folder) {
		t.Fatalf("the folder this attempt created was not released:\n%s", joined)
	}
}

// TestWorkspaceRunDocument: the native document plus the Workspace mounts: each
// folder bound at its target, the worktree's repository and objects, the cache
// socket read-only.
func TestWorkspaceRunDocument(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	fa := workspaceFolderID(os.Getuid(), "c1", "a")
	fb := workspaceFolderID(os.Getuid(), "c1", "b")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[
	  {"id":%q,"mount":"/mnt/a","lease":{"pid":%d,"live":true}},
	  {"id":%q,"mount":"/mnt/b","lease":{"pid":%d,"live":true},
	   "repo":"/srv/store/c1","repo_mount":"/srv/store","git_store":{"source":"/srv/canon","target":"/git-store"}}]}`,
		fa, os.Getpid(), fb, os.Getpid()))

	rec := &workspaceRecord{
		Name:   "c1",
		UID:    os.Getuid(),
		Unit:   workspaceUnit("c1"),
		Native: json.RawMessage(`{"options":[{"proc":["/proc"]},{"chdir":["/b/pick"]}],"command":["/bin/true"]}`),
		Attachments: []workspaceAttachment{
			{Git: "a", Target: "/a", Folder: fa},
			{Git: "b", Target: "/b", Folder: fb},
		},
		Caches: []workspaceCache{},
	}
	doc, err := workspaceRunDocument(context.Background(), rec, "c1")
	if err != nil {
		t.Fatal(err)
	}
	var out map[string]any
	if err := json.Unmarshal(doc, &out); err != nil {
		t.Fatal(err)
	}
	opts := out["options"].([]any)
	last := func() map[string]any { return opts[len(opts)-1].(map[string]any) }
	// The worktree that owns the chdir (/b/pick) is git base b: its repository
	// and objects come last, after the two folder binds.
	if len(opts) != 6 {
		t.Fatalf("options %v", opts)
	}
	if got := opts[0].(map[string]any); got["proc"] == nil {
		t.Fatalf("the native options are not first: %v", opts)
	}
	if got := opts[2].(map[string]any)["bind"].([]any); got[0] != "/mnt/a" || got[1] != "/a" {
		t.Fatalf("folder a bind %v", got)
	}
	if got := opts[3].(map[string]any)["bind"].([]any); got[0] != "/mnt/b" || got[1] != "/b" {
		t.Fatalf("folder b bind %v", got)
	}
	if got := opts[4].(map[string]any)["bind"].([]any); got[0] != "/srv/store" || got[1] != "/srv/store/c1" {
		t.Fatalf("repository bind %v", got)
	}
	if got := last()["ro-bind"]; got == nil {
		t.Fatalf("no objects ro-bind: %v", opts)
	} else if args := got.([]any); args[0] != "/srv/canon/objects" || args[1] != "/git-store/objects" {
		t.Fatalf("objects ro-bind %v", args)
	}
}

// TestWorkspaceRunDocumentNeedsTheLease: a folder not leased by this bridge is
// refused before anything runs.
func TestWorkspaceRunDocumentNeedsTheLease(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	fid := workspaceFolderID(os.Getuid(), "c1", "a")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[{"id":%q,"mount":"/mnt/a","lease":{"pid":1,"live":false}}]}`, fid))
	rec := &workspaceRecord{Name: "c1", UID: os.Getuid(), Native: json.RawMessage(`{"command":["/bin/true"]}`),
		Attachments: []workspaceAttachment{{Git: "a", Target: "/a", Folder: fid}}}
	if _, err := workspaceRunDocument(context.Background(), rec, "c1"); err == nil || !strings.Contains(err.Error(), "is not leased by this bridge") {
		t.Fatalf("run document without the lease: %v", err)
	}
}

// TestWorkspaceRunSandbox: bwrap runs with the run document and the ready file
// names this process; the exit status is the sandbox's.
func TestWorkspaceRunSandbox(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	dir, err := workspaceRuntimeDir()
	if err != nil {
		t.Fatal(err)
	}
	ready := filepath.Join(dir, "c1.ready")
	for _, c := range []struct{ exit, want int }{{0, 0}, {3, 3}} {
		f.installBwrap(0, c.exit)
		os.Remove(ready)
		err := workspaceRunSandbox(context.Background(), f.bwrap, filepath.Join(dir, "c1.yml"), ready)
		code, ok := err.(exitStatus)
		if !ok || int(code) != c.want {
			t.Fatalf("exit %d: %v (want exitStatus %d)", c.exit, err, c.want)
		}
		pid, rerr := os.ReadFile(ready)
		if rerr != nil || strings.TrimSpace(string(pid)) != fmt.Sprint(os.Getpid()) {
			t.Fatalf("ready file %q: %v", pid, rerr)
		}
		if runs, _ := os.ReadFile(f.runs); !strings.Contains(string(runs), "run "+filepath.Join(dir, "c1.yml")) {
			t.Fatalf("bwrap was not given the run document: %s", runs)
		}
	}
}

// TestWorkspaceHelp: the installed name answers --help with the usage and no
// error, and a bare `workspace` is an error that prints it.
func TestWorkspaceHelp(t *testing.T) {
	out, err := captureStdout(func() error { return workspaceCommand(context.Background(), []string{"--help"}) })
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"workspace up -f FILE", "workspace git create", "workspace down NAME"} {
		if !strings.Contains(out, want) {
			t.Fatalf("workspace --help printed %q, want %q", out, want)
		}
	}
	if err := workspaceCommand(context.Background(), nil); err == nil || !strings.Contains(err.Error(), "no workspace command") {
		t.Fatalf("bare workspace: %v", err)
	}
}

// TestWorkspaceReleaseBwrap: a release's bwrap is what an unset flag and an
// unset BWRAP_BIN resolve to, when the binary ships beside this one.
func TestWorkspaceReleaseBwrap(t *testing.T) {
	dir := t.TempDir()
	if _, ok := workspaceReleaseBwrap(dir); ok {
		t.Fatal("a directory without bin/bwrap resolved to one")
	}
	if err := os.MkdirAll(filepath.Join(dir, "bin"), 0755); err != nil {
		t.Fatal(err)
	}
	bin := filepath.Join(dir, "bin", "bwrap")
	if err := os.WriteFile(bin, nil, 0644); err != nil {
		t.Fatal(err)
	}
	if _, ok := workspaceReleaseBwrap(dir); ok {
		t.Fatal("a bin/bwrap that is not executable resolved to one")
	}
	if err := os.Chmod(bin, 0755); err != nil {
		t.Fatal(err)
	}
	if got, ok := workspaceReleaseBwrap(dir); !ok || got != bin {
		t.Fatalf("release bwrap %q, %v; want %q", got, ok, bin)
	}
	plain := t.TempDir()
	if err := os.MkdirAll(filepath.Join(plain, "bin", "bwrap"), 0755); err != nil {
		t.Fatal(err)
	}
	if _, ok := workspaceReleaseBwrap(plain); ok {
		t.Fatal("a directory named bin/bwrap resolved to one")
	}
}

// TestWorkspaceUpArgs: -f and --name are required, nothing else is accepted.
func TestWorkspaceUpArgs(t *testing.T) {
	for _, args := range [][]string{{}, {"-f", "x.yml"}, {"--name", "c1"}, {"-f", "x.yml", "--name", "c1", "extra"}} {
		if err := workspaceUpArgs(context.Background(), args); err == nil {
			t.Fatalf("workspace up %v was accepted", args)
		}
	}
	// Both spellings of every flag parse; the file is read only after that.
	err := workspaceUpArgs(context.Background(), []string{"-f", "/nonexistent/c.yml", "--name", "c1", "--bwrap", "/nonexistent/bwrap"})
	if err == nil || !strings.Contains(err.Error(), "cannot read container YAML") {
		t.Fatalf("flag parsing: %v, want the file to be the first failure", err)
	}
}

// TestWorkspaceBridgeUsesTheRecordedControlSocket: the record's control_socket
// is what the bridge's control requests go to. The unit's environment is the
// user manager's — per-user, not per-session — so it may name another socket
// or none at all when this instance's is not the default; the bridge then asked
// the wrong daemon and its first lease was refused before the sandbox started.
func TestWorkspaceBridgeUsesTheRecordedControlSocket(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	t.Setenv("BUILD_SNAPSHOTTER_CONTROL", "/some/other/socket")
	rec := &workspaceRecord{Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		ControlSocket: "/run/instance/control.sock"}
	if err := saveWorkspaceRecord(rec); err != nil {
		t.Fatal(err)
	}
	if err := workspaceBridge(context.Background(), "c1", os.Getpid(), "/bin/true"); err == nil {
		t.Fatal("the bridge returned without what its requests need")
	}
	if got := os.Getenv("BUILD_SNAPSHOTTER_CONTROL"); got != "/run/instance/control.sock" {
		t.Fatalf("the bridge asks %q, want the record's /run/instance/control.sock", got)
	}
}

// TestWorkspaceRunDocumentOverlayAttachment: an overlay attachment is bound at
// its target and nothing else: its folder has no repository, so no
// repository and no /git-store bind is made for it (overlays:, O5). A git
// attachment beside it keeps its own.
func TestWorkspaceRunDocumentOverlayAttachment(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	fo := workspaceFolderID(os.Getuid(), "c1", "o")
	fg := workspaceFolderID(os.Getuid(), "c1", "g")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[
	  {"id":%q,"mount":"/mnt/o","lease":{"pid":%d,"live":true}},
	  {"id":%q,"mount":"/mnt/g","lease":{"pid":%d,"live":true},
	   "repo":"/srv/store/root","repo_mount":"/srv/store","git_store":{"source":"/srv/canon","target":"/git-store"}}]}`,
		fo, os.Getpid(), fg, os.Getpid()))
	rec := &workspaceRecord{
		Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		Native: json.RawMessage(`{"options":[{"proc":["/proc"]}],"command":["/bin/true"]}`),
		Attachments: []workspaceAttachment{
			{Kind: attachmentOverlay, Git: "o", Target: "/o", Folder: fo},
			{Kind: attachmentGit, Git: "g", Target: "/g", Folder: fg},
		},
		Caches: []workspaceCache{},
	}
	doc, err := workspaceRunDocument(context.Background(), rec, "c1")
	if err != nil {
		t.Fatal(err)
	}
	var out map[string]any
	if err := json.Unmarshal(doc, &out); err != nil {
		t.Fatal(err)
	}
	opts := out["options"].([]any)
	// native, folder o, folder g, then git g's repository and objects: the
	// overlay contributed its bind and nothing else.
	if len(opts) != 5 {
		t.Fatalf("options %v", opts)
	}
	if got := opts[1].(map[string]any)["bind"].([]any); got[0] != "/mnt/o" || got[1] != "/o" {
		t.Fatalf("overlay bind %v", got)
	}
	if got := opts[2].(map[string]any)["bind"].([]any); got[0] != "/mnt/g" || got[1] != "/g" {
		t.Fatalf("git bind %v", got)
	}
	if got := opts[3].(map[string]any)["bind"].([]any); got[0] != "/srv/store" {
		t.Fatalf("repository bind %v", got)
	}
	if got := opts[4].(map[string]any)["ro-bind"]; got == nil {
		t.Fatalf("objects ro-bind missing: %v", opts)
	}
}

// TestWorkspaceRunDocumentOverlayOnly: a container with only an overlay
// attachment gets no repository bind at all, even when the folder view would
// carry one.
func TestWorkspaceRunDocumentOverlayOnly(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	fo := workspaceFolderID(os.Getuid(), "c1", "o")
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[{"id":%q,"mount":"/mnt/o","lease":{"pid":%d,"live":true}}]}`, fo, os.Getpid()))
	rec := &workspaceRecord{
		Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		Native:      json.RawMessage(`{"options":[{"proc":["/proc"]}],"command":["/bin/true"]}`),
		Attachments: []workspaceAttachment{{Kind: attachmentOverlay, Git: "o", Target: "/o", Folder: fo}},
		Caches:      []workspaceCache{},
	}
	doc, err := workspaceRunDocument(context.Background(), rec, "c1")
	if err != nil {
		t.Fatal(err)
	}
	var out map[string]any
	if err := json.Unmarshal(doc, &out); err != nil {
		t.Fatal(err)
	}
	if opts := out["options"].([]any); len(opts) != 2 {
		t.Fatalf("an overlay-only container has the native options and one bind: %v", opts)
	}
}

// TestWorkspaceOverlaysKeyNotInTheNativeDocument: the Workspace keys are taken
// out of the document handed to bwrap --check and the sandbox; `overlays:` must
// go with `gits:` and `caches:` (it did not in the first cut of O5, and bwrap
// refused the document as an unknown key at up).
func TestWorkspaceOverlaysKeyNotInTheNativeDocument(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "c.yml")
	body := "gits: [{name: g, target: /g}]\noverlays: [{name: o, target: /o}]\ncaches: [{name: c, target: /c.sock}]\ncommand: [/bin/true]\n"
	if err := os.WriteFile(path, []byte(body), 0600); err != nil {
		t.Fatal(err)
	}
	native, atts, caches, err := loadWorkspaceContainer(path)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if err := json.Unmarshal(native, &doc); err != nil {
		t.Fatal(err)
	}
	for _, key := range []string{"gits", "overlays", "caches"} {
		if _, still := doc[key]; still {
			t.Fatalf("the native document still carries %q (bwrap --check refuses it as an unknown key): %s", key, native)
		}
	}
	if len(atts) != 2 || len(caches) != 1 {
		t.Fatalf("attachments %v, caches %v", atts, caches)
	}
}

// TestWorkspaceRunDocumentGitBesideOverlayBindsTheRepository: with one git
// base beside an overlay base and no chdir, the repository bind, the object
// store and the gitfile check belong to the GIT base. The container test's
// case had them go to the overlay attachment (the "only one git base" rule
// saw the overlay first, since loadWorkspaceContainer records gits: before
// overlays:): /a existed while /a/git-store and the repository bind did not
// (git_beside_overlay_bound measured a git folder with no mount in its
// view), and a client running git in /a got "/a/.git names no repository".
func TestWorkspaceRunDocumentGitBesideOverlayBindsTheRepository(t *testing.T) {
	f := newUpFixture(t)
	f.setenv()
	stub := &daemonStub{}
	stub.start(t)
	fo := workspaceFolderID(os.Getuid(), "c1", "o")
	fg := workspaceFolderID(os.Getuid(), "c1", "g")
	// The order loadWorkspaceContainer builds: the gits: entry first.
	stub.want([]string{"-op", "ls"}, fmt.Sprintf(`{"folders":[
	  {"id":%q,"mount":"/mnt/g","lease":{"pid":%d,"live":true},
	   "repo":"/srv/store/root","repo_mount":"/srv/store","git_store":{"source":"/srv/canon","target":"/git-store"}},
	  {"id":%q,"mount":"/mnt/o","lease":{"pid":%d,"live":true},
	   "repo":"","repo_mount":"","git_store":{"source":"","target":"/git-store"}}]}`,
		fg, os.Getpid(), fo, os.Getpid()))
	rec := &workspaceRecord{
		Name: "c1", UID: os.Getuid(), Unit: workspaceUnit("c1"),
		Native: json.RawMessage(`{"options":[{"proc":["/proc"]}],"command":["/bin/true"]}`),
		Attachments: []workspaceAttachment{
			{Kind: attachmentGit, Git: "g", Target: "/a", Folder: fg},
			{Kind: attachmentOverlay, Git: "o", Target: "/o", Folder: fo},
		},
		Caches: []workspaceCache{},
	}
	doc, err := workspaceRunDocument(context.Background(), rec, "c1")
	if err != nil {
		t.Fatalf("the repository of the git base was not bound: %v", err)
	}
	var out map[string]any
	if err := json.Unmarshal(doc, &out); err != nil {
		t.Fatal(err)
	}
	opts := out["options"].([]any)
	if len(opts) != 5 {
		t.Fatalf("options %v: want native, git bind, overlay bind, repository bind, objects ro-bind", opts)
	}
	for i, want := range map[int]struct{ src, dst string }{
		1: {"/mnt/g", "/a"},
		2: {"/mnt/o", "/o"},
		3: {"/srv/store", "/srv/store/root"},
	} {
		got, _ := opts[i].(map[string]any)["bind"].([]any)
		if len(got) != 2 || got[0] != want.src || got[1] != want.dst {
			t.Fatalf("bind %d = %v, want %s at %s: %v", i, got, want.src, want.dst, opts)
		}
	}
	// The object store of the GIT base's canonical repository (the port the
	// document carries: /srv/canon), inside the git base's repository mount.
	if got, _ := opts[4].(map[string]any)["ro-bind"].([]any); len(got) != 2 || got[0] != "/srv/canon/objects" || got[1] != "/git-store/objects" {
		t.Fatalf("objects ro-bind %v: the git base's store", got)
	}
}
