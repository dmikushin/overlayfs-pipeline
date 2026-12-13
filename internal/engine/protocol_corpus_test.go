//go:build testhooks

package engine

// The control socket's protocol corpus (tests/protocol/README.md states the
// wire format, with a file:line for every claim). One request at a time, the
// recorded answer is (exit, reply error, stdout, stderr) for a known
// (argv, descriptor names).
//
// The daemon is a workspaced built from this tree, on a socket under
// t.TempDir(). It is not daemon() in this process. engineBin() here is the
// test binary (main.go:151-156); a request that passes checkRequest is exec'd
// as request-supervisor of that binary (daemon.go:1227-1232), and TestMain
// does not dispatch request-supervisor (unit_test.go:33-62), so the child
// hangs in its own session (daemon.go:1260). A probe that did that left the
// child behind. The start/stop is the handover test's: Start, then signal
// that pid and Wait (handover_name_test.go:55-68). The config is initPipeline,
// as the package's other tests build one (folder_test.go:26-28).
//
// PROTOCOL_CORPUS_UPDATE=1 rewrites tests/protocol/<case>.golden.

import (
	"bytes"
	"encoding/json"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

const (
	corpusUpdateVar = "PROTOCOL_CORPUS_UPDATE"
	corpusDir       = "../../tests/protocol"
	corpusRequestID = "000000000000"
)

// corpusCase is one request, or one proof about framing.
type corpusCase struct {
	name    string
	argv    []string
	extra   []string // descriptor names after stdin, stdout, stderr
	quiet   bool
	framing string // "", "closed", "malformed", "truncated", "busy", "timeout"
}

// corpusCases is one request per clientCommands entry (daemon.go:50), plus the
// refusals a client meets before a command runs.
func corpusCases() []corpusCase {
	return []corpusCase{
		// status -json: the text form embeds a host snapshot (free bytes, cgroup
		// pids) that is not the protocol. -json is one object, so volatile
		// fields are replaced by key.
		{name: "status", argv: []string{"status", "-json"}},
		{name: "ps", argv: []string{"ps"}},
		{name: "list", argv: []string{"list"}},
		{name: "head", argv: []string{"head"}},
		{name: "project", argv: []string{"project"}},
		{name: "config", argv: []string{"config"}},
		// logs of one id: with no id the command prints the whole audit log, which
		// contains every earlier request of this run.
		{name: "logs", argv: []string{"logs", corpusRequestID}},
		{name: "explain", argv: []string{"explain", corpusRequestID}},
		{name: "sweep", argv: []string{"sweep"}},
		{name: "up", argv: []string{"up", "-file-fd", "3"}, extra: []string{"project-file"}},
		{name: "down", argv: []string{"down", "-project", "alpha"}},
		{name: "folder", argv: []string{"folder", "-op", "ls"}},

		{name: "quiet", argv: []string{"status", "-json"}, quiet: true},

		{name: "refuse-empty", argv: []string{}},
		{name: "refuse-unknown", argv: []string{"frobnicate"}},
		{name: "refuse-operator-run", argv: []string{"run"}},
		{name: "refuse-operator-sweep-apply", argv: []string{"sweep", "-apply"}},
		{name: "refuse-fd-count", argv: []string{"status"}, extra: []string{"extra"}},
		{name: "refuse-double-dash", argv: []string{"down", "--", "-project"}},
		{name: "refuse-flag", argv: []string{"ps", "-verbose"}},
		{name: "refuse-value", argv: []string{"down", "-project", "Bad_Name"}},
		{name: "refuse-twice", argv: []string{"down", "-project", "a", "-project", "b"}},
		{name: "refuse-requires", argv: []string{"down"}},
		{name: "refuse-fd-flags", argv: []string{"folder", "-op", "create", "-project", "alpha", "-objects-fd", "3"}},
		{name: "refuse-positional", argv: []string{"ps", "extra"}},
		{name: "refuse-closed", framing: "closed"},
		{name: "refuse-malformed", framing: "malformed"},
		{name: "refuse-truncated", framing: "truncated"},
		{name: "refuse-busy", framing: "busy"},
		// Connects and sends nothing. The reply is Go's net.OpError for the
		// unix read, after request_timeout_seconds (daemon.go:1018, net/unixsock.go).
		{name: "refuse-timeout", framing: "timeout"},
	}
}

// corpusDaemon is the workspaced under test.
type corpusDaemon struct {
	dir  string
	bin  string
	pid  int
	cmd  *exec.Cmd
	log  *os.File
	sock string
}

// startCorpusDaemon builds workspaced, inits a private config, and serves it.
// The process is this test's child (no new session) with parent-death SIGKILL,
// so a killed test takes the daemon with it. Cleanup signals that pid only.
func startCorpusDaemon(t *testing.T, dir string) *corpusDaemon {
	t.Helper()
	bin := filepath.Join(dir, "workspaced")
	build := exec.Command("go", "build", "-tags", "testhooks", "-o", bin, "./cmd/workspaced")
	build.Dir = corpusModuleRoot(t)
	build.Env = append(os.Environ(), "GO111MODULE=on")
	if out, err := build.CombinedOutput(); err != nil {
		t.Fatalf("build workspaced: %v\n%s", err, out)
	}
	configPath := filepath.Join(dir, "config.json")
	if err := initPipeline([]string{"-config", configPath,
		"-root", filepath.Join(dir, "root"),
		"-socket", filepath.Join(dir, "s", "plugin.sock"),
		"-state", filepath.Join(dir, "state"),
		"-view", filepath.Join(dir, "view"),
		"-projects", filepath.Join(dir, "projects"),
		"-project-path", filepath.Join(dir, "src"),
		"-control", filepath.Join(dir, "s", "control.sock"),
		"-log-file", filepath.Join(dir, "audit.jsonl"),
		"-user-quota", "off",
		"-min-free-bytes", "0",
		// 1s, not the service default: refuse-timeout waits this long. The other
		// cases send at once; the deadline only bounds the request read.
		"-request-timeout", "1",
		"-cleanup-timeout", "1",
		"-readonly-plugin-timeout", "5",
		"-reap-interval", "3600",
		"-maintenance-interval", "3600",
		"-maintenance-min-interval", "3600",
		"-max-clients", "1",
		"-max-clients-per-uid", "1",
		"-read-only-clients", "1",
	}); err != nil {
		t.Fatal(err)
	}
	src := filepath.Join(dir, "src", "alpha")
	if err := os.MkdirAll(src, 0700); err != nil {
		t.Fatal(err)
	}
	logf, err := os.Create(filepath.Join(dir, "daemon.log"))
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(bin, "daemon", "-config", configPath)
	cmd.Stdout, cmd.Stderr = logf, logf
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
	if err := cmd.Start(); err != nil {
		logf.Close()
		t.Fatal(err)
	}
	d := &corpusDaemon{dir: dir, bin: bin, pid: cmd.Process.Pid, cmd: cmd, log: logf,
		sock: filepath.Join(dir, "s", "control.sock")}
	t.Cleanup(func() { d.stop(t) })
	d.waitServing(t)
	return d
}

// stop signals the daemon pid this test started, then any child of that pid
// that is still alive. Each kill is one pid, tracked by this test. A process
// is never chosen by matching its command line: that pattern also matches
// other runs on this host.
func (d *corpusDaemon) stop(t *testing.T) {
	t.Helper()
	kids := descendantPIDs(d.pid)
	_ = d.cmd.Process.Signal(syscall.SIGTERM)
	done := make(chan struct{})
	go func() { _ = d.cmd.Wait(); close(done) }()
	select {
	case <-done:
	case <-time.After(8 * time.Second):
		_ = d.cmd.Process.Kill()
		<-done
	}
	for _, pid := range kids {
		if processAlive(pid) {
			_ = syscall.Kill(pid, syscall.SIGKILL)
		}
	}
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		left := processesContaining(d.dir)
		if len(left) == 0 {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	d.log.Close()
}

func (d *corpusDaemon) waitServing(t *testing.T) {
	t.Helper()
	deadline := time.Now().Add(30 * time.Second)
	var last error
	for time.Now().Before(deadline) {
		res, err := d.roundTrip(t, corpusCase{argv: []string{"status"}, name: "probe"})
		if err != nil {
			last = err
			time.Sleep(20 * time.Millisecond)
			continue
		}
		if res.exit == 0 {
			return
		}
		last = fmt.Errorf("exit %d: %s", res.exit, res.errText)
		if strings.Contains(res.errText, "starting since") || strings.Contains(res.errText, "not serving") {
			time.Sleep(20 * time.Millisecond)
			continue
		}
		break
	}
	t.Fatalf("daemon pid %d did not serve: %v\nlog:\n%s", d.pid, last, d.logTail())
}

func (d *corpusDaemon) logTail() string {
	data, err := os.ReadFile(d.log.Name())
	if err != nil {
		return err.Error()
	}
	if len(data) > 4000 {
		data = data[len(data)-4000:]
	}
	return string(data)
}

// corpusResult is one request's wire reply and the bytes on its descriptors.
type corpusResult struct {
	exit    int
	errText string
	request string
	stdout  string
	stderr  string
}

func (d *corpusDaemon) roundTrip(t *testing.T, c corpusCase) (corpusResult, error) {
	t.Helper()
	if c.framing == "busy" {
		return d.busy(t)
	}
	if c.framing == "timeout" {
		return d.idleTimeout(t)
	}
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: d.sock, Net: "unix"})
	if err != nil {
		return corpusResult{}, err
	}
	defer conn.Close()
	files, err := corpusFiles(d.dir, c)
	if err != nil {
		return corpusResult{}, err
	}
	defer func() {
		for _, f := range files {
			f.Close()
		}
	}()
	line, err := corpusLine(c)
	if err != nil {
		return corpusResult{}, err
	}
	if _, _, err := conn.WriteMsgUnix([]byte(line), unix.UnixRights(corpusFDs(files)...), nil); err != nil {
		return corpusResult{}, err
	}
	if c.framing == "closed" {
		if err := conn.CloseWrite(); err != nil {
			return corpusResult{}, err
		}
	}
	_ = conn.SetReadDeadline(time.Now().Add(20 * time.Second))
	var reply bytes.Buffer
	buf := make([]byte, 4096)
	for !bytes.Contains(reply.Bytes(), []byte{'\n'}) {
		n, rerr := conn.Read(buf)
		if n > 0 {
			reply.Write(buf[:n])
		}
		if rerr != nil {
			return corpusResult{}, fmt.Errorf("read reply: %w after %q", rerr, reply.String())
		}
	}
	var r controlReply
	raw := bytes.SplitN(reply.Bytes(), []byte{'\n'}, 2)[0]
	if err := json.Unmarshal(raw, &r); err != nil {
		return corpusResult{}, fmt.Errorf("reply %q: %w", raw, err)
	}
	return corpusResult{exit: r.Exit, errText: r.Error, request: r.Request,
		stdout: corpusRead(files[1]), stderr: corpusRead(files[2])}, nil
}

// busy holds the one unread slot max_clients_per_uid allows, then records the
// next connection's refusal (exit 75, daemon.go:517-522).
func (d *corpusDaemon) busy(t *testing.T) (corpusResult, error) {
	t.Helper()
	hold, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: d.sock, Net: "unix"})
	if err != nil {
		return corpusResult{}, err
	}
	defer hold.Close()
	// The first connection is admitted as unread. Give the daemon that accept
	// before the second dial, or both can pass connect().
	time.Sleep(50 * time.Millisecond)
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: d.sock, Net: "unix"})
	if err != nil {
		return corpusResult{}, err
	}
	defer conn.Close()
	_ = conn.SetReadDeadline(time.Now().Add(5 * time.Second))
	var reply bytes.Buffer
	buf := make([]byte, 4096)
	for !bytes.Contains(reply.Bytes(), []byte{'\n'}) {
		n, rerr := conn.Read(buf)
		if n > 0 {
			reply.Write(buf[:n])
		}
		if rerr != nil {
			return corpusResult{}, fmt.Errorf("busy reply: %w after %q", rerr, reply.String())
		}
	}
	var r controlReply
	raw := bytes.SplitN(reply.Bytes(), []byte{'\n'}, 2)[0]
	if err := json.Unmarshal(raw, &r); err != nil {
		return corpusResult{}, fmt.Errorf("busy reply %q: %w", raw, err)
	}
	return corpusResult{exit: r.Exit, errText: r.Error, request: r.Request}, nil
}

// idleTimeout records the reply to a client that connects and sends nothing.
// The client deadline is longer than the daemon's request timeout, so the
// recorded error is the daemon's, not the client's.
func (d *corpusDaemon) idleTimeout(t *testing.T) (corpusResult, error) {
	t.Helper()
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: d.sock, Net: "unix"})
	if err != nil {
		return corpusResult{}, err
	}
	defer conn.Close()
	_ = conn.SetReadDeadline(time.Now().Add(20 * time.Second))
	var reply bytes.Buffer
	buf := make([]byte, 4096)
	for !bytes.Contains(reply.Bytes(), []byte{'\n'}) {
		n, rerr := conn.Read(buf)
		if n > 0 {
			reply.Write(buf[:n])
		}
		if rerr != nil {
			return corpusResult{}, fmt.Errorf("timeout reply: %w after %q", rerr, reply.String())
		}
	}
	var r controlReply
	raw := bytes.SplitN(reply.Bytes(), []byte{'\n'}, 2)[0]
	if err := json.Unmarshal(raw, &r); err != nil {
		return corpusResult{}, fmt.Errorf("timeout reply %q: %w", raw, err)
	}
	return corpusResult{exit: r.Exit, errText: r.Error, request: r.Request}, nil
}

func corpusFiles(dir string, c corpusCase) ([]*os.File, error) {
	var files []*os.File
	for _, name := range []string{"stdin", "stdout", "stderr"} {
		f, err := os.CreateTemp(dir, "stdio-"+name+"-")
		if err != nil {
			return nil, err
		}
		files = append(files, f)
	}
	nExtra := len(c.extra)
	if c.framing == "truncated" {
		nExtra = 4 // 3 stdio + 4 extras = 7 > maxDescriptors
	}
	for i := 0; i < nExtra; i++ {
		name := "extra"
		if i < len(c.extra) {
			name = c.extra[i]
		}
		f, err := os.CreateTemp(dir, "fd-"+name+"-")
		if err != nil {
			return nil, err
		}
		if name == "project-file" {
			body := "version: 1\nproject: alpha\npath: " + filepath.Join(dir, "src", "alpha") + "\n"
			if _, err := f.WriteString(body); err != nil {
				f.Close()
				return nil, err
			}
			if _, err := f.Seek(0, 0); err != nil {
				f.Close()
				return nil, err
			}
		}
		files = append(files, f)
	}
	return files, nil
}

func corpusLine(c corpusCase) (string, error) {
	switch c.framing {
	case "closed":
		return `{"argv":["status"]}`, nil // no newline; the caller half-closes
	case "malformed":
		return "{not json}\n", nil
	case "truncated":
		return "{\"argv\":[\"status\"]}\n", nil
	case "":
	default:
		return "", fmt.Errorf("unknown framing %q", c.framing)
	}
	req := controlRequest{Argv: c.argv, Quiet: c.quiet}
	data, err := json.Marshal(req)
	if err != nil {
		return "", err
	}
	return string(data) + "\n", nil
}

func corpusFDs(files []*os.File) []int {
	fds := make([]int, len(files))
	for i, f := range files {
		fds[i] = int(f.Fd())
	}
	return fds
}

func corpusRead(f *os.File) string {
	data, err := os.ReadFile(f.Name())
	if err != nil {
		return err.Error()
	}
	return string(data)
}

// corpusVolatileKeys are JSON keys and `key=` attributes whose values are the
// run's, not the protocol's. The placeholder is the key, so a later diff shows
// which field moved.
var corpusVolatileKeys = []string{
	"time", "pid", "daemon_pid", "peer_pid", "child", "seconds", "boot_id",
	"invocation", "daemon_started", "daemon_uptime_seconds", "started",
	"used_bytes", "used_inodes", "free_bytes", "free_inodes",
	// The build's git id changes when this tree is committed, and the rest is
	// the host at the moment of the request, not the socket protocol.
	"release", "daemon_release", "fs_avail_bytes", "memory_current_bytes",
	"memory_limit_bytes", "space", "space_breakdown", "quota",
}

// corpusNormalize replaces this run's temp directory, this reply's request id,
// and the values of corpusVolatileKeys. It does not match an arbitrary path,
// pid or hex string.
func corpusNormalize(s, dir, requestID string) string {
	if dir != "" {
		s = strings.ReplaceAll(s, dir, "<tmpdir>")
	}
	s = replaceBounded(s, requestID, "<request-id>", isHex)
	s = normalizeJSONValues(s)
	s = normalizeAttrs(s)
	if strings.Contains(s, "max_clients_per_uid") {
		s = strings.ReplaceAll(s, "uid "+strconv.Itoa(os.Getuid()), "uid <uid>")
	}
	return s
}

func isHex(b byte) bool {
	return (b >= '0' && b <= '9') || (b >= 'a' && b <= 'f') || (b >= 'A' && b <= 'F')
}

// replaceBounded replaces TOKEN where neither neighbour is in class.
func replaceBounded(s, token, with string, class func(byte) bool) string {
	if token == "" {
		return s
	}
	var b strings.Builder
	for {
		i := strings.Index(s, token)
		if i < 0 {
			b.WriteString(s)
			return b.String()
		}
		left := i == 0 || !class(s[i-1])
		right := i+len(token) == len(s) || !class(s[i+len(token)])
		if left && right {
			b.WriteString(s[:i])
			b.WriteString(with)
		} else {
			b.WriteString(s[:i+len(token)])
		}
		s = s[i+len(token):]
	}
}

func marshalCorpus(v any) ([]byte, error) {
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	if err := enc.Encode(v); err != nil {
		return nil, err
	}
	return bytes.TrimSuffix(buf.Bytes(), []byte{'\n'}), nil
}

func normalizeJSONValues(s string) string {
	lines := strings.Split(s, "\n")
	for i, line := range lines {
		trim := strings.TrimSpace(line)
		if trim == "" || (trim[0] != '{' && trim[0] != '[') {
			continue
		}
		var v any
		if err := json.Unmarshal([]byte(trim), &v); err != nil {
			continue
		}
		blankVolatile(v)
		data, err := marshalCorpus(v)
		if err != nil {
			continue
		}
		lines[i] = strings.Replace(line, trim, string(data), 1)
	}
	return strings.Join(lines, "\n")
}

func blankVolatile(v any) {
	switch x := v.(type) {
	case map[string]any:
		for k, child := range x {
			if corpusKeyVolatile(k) {
				x[k] = "<" + k + ">"
				continue
			}
			blankVolatile(child)
		}
	case []any:
		for _, child := range x {
			blankVolatile(child)
		}
	}
}

func corpusKeyVolatile(k string) bool {
	for _, name := range corpusVolatileKeys {
		if k == name {
			return true
		}
	}
	return false
}

func normalizeAttrs(s string) string {
	for _, key := range corpusVolatileKeys {
		s = replaceAttr(s, key, "<"+key+">")
	}
	return s
}

func replaceAttr(s, key, with string) string {
	prefix := key + "="
	var b strings.Builder
	for {
		i := strings.Index(s, prefix)
		if i < 0 {
			b.WriteString(s)
			return b.String()
		}
		if i > 0 && s[i-1] != ' ' && s[i-1] != '\n' {
			b.WriteString(s[:i+1])
			s = s[i+1:]
			continue
		}
		b.WriteString(s[:i])
		b.WriteString(prefix + with)
		rest := s[i+len(prefix):]
		j := 0
		if strings.HasPrefix(rest, `"`) {
			j = 1
			for j < len(rest) && rest[j] != '"' {
				j++
			}
			if j < len(rest) {
				j++
			}
		} else {
			for j < len(rest) && rest[j] != ' ' && rest[j] != '\n' {
				j++
			}
		}
		s = rest[j:]
	}
}

func corpusText(c corpusCase, r corpusResult, dir string) string {
	norm := func(s string) string { return corpusNormalize(s, dir, r.request) }
	var b strings.Builder
	field := func(key, value string) {
		value = strings.TrimSuffix(norm(value), "\n")
		lines := strings.Split(value, "\n")
		if len(lines) == 1 {
			b.WriteString(key + ": " + lines[0] + "\n")
			return
		}
		b.WriteString(key + ": |\n")
		for _, l := range lines {
			b.WriteString("  " + l + "\n")
		}
	}
	field("argv", strings.Join(c.argv, " "))
	names := append([]string{"stdin", "stdout", "stderr"}, c.extra...)
	if c.framing == "truncated" {
		names = append(names, "extra", "extra", "extra", "extra")
	}
	if c.framing == "busy" || c.framing == "timeout" {
		field("fds", "")
	} else {
		field("fds", strings.Join(names, " "))
	}
	field("quiet", strconv.FormatBool(c.quiet))
	field("framing", c.framing)
	if r.request != "" {
		field("reply.request", "<request-id>")
	} else {
		field("reply.request", "")
	}
	field("reply.exit", strconv.Itoa(r.exit))
	field("reply.error", r.errText)
	field("stdout", r.stdout)
	field("stderr", r.stderr)
	return b.String()
}

func corpusModuleRoot(t *testing.T) string {
	t.Helper()
	_, file, _, ok := runtime.Caller(0)
	if !ok {
		t.Fatal("runtime.Caller failed")
	}
	return filepath.Dir(filepath.Dir(filepath.Dir(file)))
}

func descendantPIDs(root int) []int {
	ppid := map[int]int{}
	entries, err := os.ReadDir("/proc")
	if err != nil {
		return nil
	}
	var pids []int
	for _, e := range entries {
		pid, err := strconv.Atoi(e.Name())
		if err != nil {
			continue
		}
		data, err := os.ReadFile(filepath.Join("/proc", e.Name(), "status"))
		if err != nil {
			continue
		}
		for _, line := range strings.Split(string(data), "\n") {
			if strings.HasPrefix(line, "PPid:") {
				n, _ := strconv.Atoi(strings.TrimSpace(strings.TrimPrefix(line, "PPid:")))
				ppid[pid] = n
				pids = append(pids, pid)
			}
		}
	}
	var out []int
	var walk func(int)
	walk = func(p int) {
		for _, pid := range pids {
			if ppid[pid] == p {
				out = append(out, pid)
				walk(pid)
			}
		}
	}
	walk(root)
	return out
}

func processesContaining(substr string) []int {
	entries, err := os.ReadDir("/proc")
	if err != nil {
		return nil
	}
	var out []int
	for _, e := range entries {
		pid, err := strconv.Atoi(e.Name())
		if err != nil {
			continue
		}
		data, err := os.ReadFile(filepath.Join("/proc", e.Name(), "cmdline"))
		if err != nil {
			continue
		}
		if strings.Contains(strings.ReplaceAll(string(data), "\x00", " "), substr) {
			out = append(out, pid)
		}
	}
	return out
}

func TestProtocolCorpus(t *testing.T) {
	update := os.Getenv(corpusUpdateVar) != ""
	seen := map[string]bool{}
	for _, c := range corpusCases() {
		if seen[c.name] {
			t.Fatalf("case %q is declared twice", c.name)
		}
		seen[c.name] = true
	}
	dir := t.TempDir()
	// Registered first, so it runs after stop (Cleanup is LIFO).
	t.Cleanup(func() {
		left := processesContaining(dir)
		if len(left) != 0 {
			t.Errorf("processes still carrying %s: %v", dir, left)
		}
	})
	d := startCorpusDaemon(t, dir)
	for _, c := range corpusCases() {
		c := c
		t.Run(c.name, func(t *testing.T) {
			res, err := d.roundTrip(t, c)
			if err != nil {
				t.Fatalf("%v\ndaemon log:\n%s", err, d.logTail())
			}
			if kids := descendantPIDs(d.pid); len(kids) != 0 {
				time.Sleep(200 * time.Millisecond)
				if kids = descendantPIDs(d.pid); len(kids) != 0 {
					t.Errorf("daemon %d still has children %v after %s", d.pid, kids, c.name)
				}
			}
			got := corpusText(c, res, dir)
			path := filepath.Join(corpusDir, c.name+".golden")
			if update {
				if err := os.MkdirAll(corpusDir, 0755); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(path, []byte(got), 0644); err != nil {
					t.Fatal(err)
				}
				t.Logf("wrote %s", path)
				return
			}
			want, err := os.ReadFile(path)
			if err != nil {
				t.Fatalf("%v (regenerate with %s=1)", err, corpusUpdateVar)
			}
			if string(want) != got {
				t.Fatalf("%s differs from %s\ngot:\n%s", c.name, path, got)
			}
		})
	}
}
