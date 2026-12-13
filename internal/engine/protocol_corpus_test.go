//go:build testhooks

package engine

// The control socket's protocol corpus: what a client sends and what it gets
// back, one request at a time (tests/protocol/README.md states the wire
// format with a file:line for every claim). A later implementation is checked
// by sending the same requests and comparing the same recordings.
//
// The daemon is the package's own daemon() - the accept loop, the start gate,
// the request handlers - on a socket under t.TempDir(), never the live
// service's. Its request processes are started from engineBin(); here that is
// the Go test runner, which runs no engine command, so every case records the
// protocol's own layer: the request line and descriptors, the schema
// (checkRequest), the framing (readRequest) and the start gate. The cases that
// reach a command process are listed in the README's Gaps.
//
// PROTOCOL_CORPUS_UPDATE=1 rewrites tests/protocol/<case>.golden instead of
// comparing.

import (
	"bytes"
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// corpusUpdateVar, when set, regenerates the goldens.
const corpusUpdateVar = "PROTOCOL_CORPUS_UPDATE"

// corpusDir is the goldens' directory, relative to this package's.
const corpusDir = "../../tests/protocol"

// corpusRequestID is the request id some cases carry: the schemas' pattern
// (12 hex digits) accepts it and no record has it.
const corpusRequestID = "000000000000"

// corpusCase is one request, or one proof about framing.
type corpusCase struct {
	name string // the golden's file name, without .golden
	argv []string
	// extra: descriptors after stdin, stdout and stderr, by NAME (the golden
	// records names; the numbers differ from run to run).
	extra []string
	// quiet is controlRequest.Quiet (daemon.go:209).
	quiet bool
	// framing: "" (a request line), "closed" (the connection closed after a
	// line with no newline), "malformed" (a line that is not a request).
	framing string
}

// corpusCases: one representative request per kind clientCommands allows
// (daemon.go:50), and the refusals a client meets before a command runs.
func corpusCases() []corpusCase {
	return []corpusCase{
		// The allow-list (daemon.go:50), one request per kind.
		{name: "status", argv: []string{"status"}},
		{name: "status-json", argv: []string{"status", "-json"}},
		{name: "ps", argv: []string{"ps"}},
		{name: "list", argv: []string{"list"}},
		{name: "head", argv: []string{"head"}},
		{name: "project", argv: []string{"project", "-project", "alpha"}},
		{name: "config", argv: []string{"config", "-project", "alpha"}},
		{name: "logs", argv: []string{"logs", corpusRequestID}},
		{name: "explain", argv: []string{"explain", corpusRequestID}},
		{name: "sweep", argv: []string{"sweep"}},
		{name: "up", argv: []string{"up", "-file-fd", "3"}, extra: []string{"project-file"}},
		{name: "up-overlay", argv: []string{"up", "-file-fd", "3", "-kind", "overlay", "-tar-fd", "4",
			"-tar-bytes", "0", "-tar-sha256", strings.Repeat("0", 64)}, extra: []string{"project-file", "tar"}},
		{name: "down", argv: []string{"down", "-project", "alpha"}},
		{name: "folder", argv: []string{"folder", "-op", "ls"}},

		// The request's other fields: quiet (daemon.go:209).
		{name: "quiet", argv: []string{"status"}, quiet: true},

		// checkRequest (daemon.go:133) refusals, one per branch.
		{name: "refuse-empty", argv: []string{}},
		{name: "refuse-unknown", argv: []string{"frobnicate"}},
		{name: "refuse-operator-run", argv: []string{"run"}},
		{name: "refuse-operator-sweep-apply", argv: []string{"sweep", "-apply"}},
		{name: "refuse-fd-count", argv: []string{"status"}, extra: []string{"project-file"}},
		{name: "refuse-double-dash", argv: []string{"down", "--", "-project"}},
		{name: "refuse-flag", argv: []string{"ps", "-verbose"}},
		{name: "refuse-value", argv: []string{"down", "-project", "Bad_Name"}},
		{name: "refuse-twice", argv: []string{"down", "-project", "a", "-project", "b"}},
		{name: "refuse-requires", argv: []string{"down"}},
		{name: "refuse-fd-flags", argv: []string{"folder", "-op", "create", "-project", "alpha", "-objects-fd", "3"}},
		{name: "refuse-positional", argv: []string{"ps", "extra"}},

		// readRequest (daemon.go:972) refusals.
		{name: "refuse-closed", framing: "closed"},
		{name: "refuse-malformed", framing: "malformed"},
	}
}

// corpusDaemon is the daemon under test.
type corpusDaemon struct {
	dir    string
	cfg    *Config
	client *net.UnixConn
}

// startCorpusDaemon makes the config with initPipeline (as the package's other
// daemon tests do), serves it with daemon(), and waits for the start gate to
// open.
func startCorpusDaemon(t *testing.T, dir string) *corpusDaemon {
	t.Helper()
	configPath := filepath.Join(dir, "config.json")
	if err := initPipeline([]string{"-config", configPath,
		"-root", filepath.Join(dir, "root"), "-socket", filepath.Join(dir, "s", "plugin.sock"),
		"-state", filepath.Join(dir, "state"), "-view", filepath.Join(dir, "view"),
		"-control", filepath.Join(dir, "s", "control.sock"),
		"-user-quota", "off", "-request-timeout", "2", "-reap-interval", "1"}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "state", "head"), []byte("gen-1\n"), 0600); err != nil {
		t.Fatal(err)
	}
	cfg, err := loadConfig(configPath)
	if err != nil {
		t.Fatal(err)
	}
	// daemon()'s start reads the program's own arguments (os.Args[1:]) for its
	// dispatch before it serves, and hands os.Args[0] to a successor. In this
	// binary they are the Go test runner's (the harness passes -test.*), so
	// the daemon is given the program's for the length of the start.
	savedArgs := os.Args
	os.Args = []string{savedArgs[0], "daemon", "-config", configPath}
	// daemon() moves a systemd build of its main under a memory cap when it is
	// stopped with SIGTERM (its stop path, not the context's): the corpus
	// stops it by context alone, so the SIGTERM it never sends must not land
	// on the test runner's default handler.
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- daemon(ctx, cfg, cfg.Control) }()
	os.Args = savedArgs
	t.Cleanup(func() {
		cancel()
		select {
		case <-done:
		case <-time.After(15 * time.Second):
			t.Errorf("daemon() did not return within 15 s of its context's cancellation")
		}
	})
	// The socket is made before the start, but a request is answered by the
	// start gate until a start attempt succeeded: wait for the gate to be open.
	deadline := time.Now().Add(30 * time.Second)
	for {
		startGate.Lock()
		reason := startGate.reason
		startGate.Unlock()
		if reason == "" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("the start gate stayed closed for 30 s: %s", reason)
		}
		time.Sleep(10 * time.Millisecond)
	}
	var conn *net.UnixConn
	for {
		conn, err = net.DialUnix("unix", nil, &net.UnixAddr{Name: cfg.Control, Net: "unix"})
		if err == nil {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("the control socket %s did not accept a connection: %v", cfg.Control, err)
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Cleanup(func() { conn.Close() })
	return &corpusDaemon{dir: dir, cfg: cfg, client: conn}
}

// corpusResult is what one case recorded.
type corpusResult struct {
	reply  controlReply
	stdout string
	stderr string
}

// run sends one case's request and reads the reply line and what its output
// descriptors received.
func (d *corpusDaemon) run(t *testing.T, c corpusCase) corpusResult {
	t.Helper()
	conn := d.client
	if c.framing == "closed" {
		var err error
		conn, err = net.DialUnix("unix", nil, &net.UnixAddr{Name: d.cfg.Control, Net: "unix"})
		if err != nil {
			t.Fatal(err)
		}
		defer conn.Close()
	}
	var files []*os.File
	for _, name := range []string{"stdin", "stdout", "stderr"} {
		f, err := os.CreateTemp(d.dir, "stdio-"+name+"-")
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		files = append(files, f)
	}
	for _, name := range c.extra {
		var data []byte
		if name == "project-file" {
			data = []byte("version: 1\nproject: probe\npath: " + filepath.Join(d.dir, "src", "probe") + "\n")
		}
		f, err := os.CreateTemp(d.dir, "fd-"+name+"-")
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		if _, err := f.Write(data); err != nil {
			t.Fatal(err)
		}
		if _, err := f.Seek(0, 0); err != nil {
			t.Fatal(err)
		}
		files = append(files, f)
	}

	var line string
	switch c.framing {
	case "closed":
		line = `{"argv":["status"]}`
	case "malformed":
		line = "{not json}\n"
	default:
		line = `{"argv":` + corpusJSONStrings(c.argv) + "}"
		if c.quiet {
			line = `{"argv":` + corpusJSONStrings(c.argv) + `,"quiet":true}`
		}
		line += "\n"
	}
	// One write: the request line and every descriptor (what the client's
	// callRequestReply does, daemon.go:1555).
	if _, _, err := conn.WriteMsgUnix([]byte(line), unix.UnixRights(corpusFDs(files)...), nil); err != nil {
		t.Fatalf("write the request: %v", err)
	}
	// The wait is not a timeout of the protocol but of the test: a request the
	// handler answers slower than this records no reply at all.
	_ = conn.SetReadDeadline(time.Now().Add(30 * time.Second))
	var reply bytes.Buffer
	buf := make([]byte, 4096)
	for !bytes.Contains(reply.Bytes(), []byte{'\n'}) {
		n, err := conn.Read(buf)
		if err != nil {
			t.Fatalf("read the reply: %v after %d bytes", err, reply.Len())
		}
		reply.Write(buf[:n])
	}
	_ = conn.SetReadDeadline(time.Time{})
	var r controlReply
	if err := json.Unmarshal(bytes.SplitN(reply.Bytes(), []byte{'\n'}, 2)[0], &r); err != nil {
		t.Fatalf("the reply %.200q is not a controlReply: %v", reply.String(), err)
	}
	return corpusResult{reply: r, stdout: corpusRead(t, files[1]), stderr: corpusRead(t, files[2])}
}

func corpusFDs(files []*os.File) []int {
	fds := make([]int, len(files))
	for i, f := range files {
		fds[i] = int(f.Fd())
	}
	return fds
}

// corpusRead is everything FILE received so far.
func corpusRead(t *testing.T, f *os.File) string {
	t.Helper()
	data, err := os.ReadFile(f.Name())
	if err != nil {
		t.Fatal(err)
	}
	return string(data)
}

// corpusJSONStrings spells a []string as JSON on one line.
func corpusJSONStrings(values []string) string {
	var b strings.Builder
	b.WriteByte('[')
	for i, v := range values {
		if i > 0 {
			b.WriteByte(',')
		}
		b.WriteByte('"')
		for _, r := range v {
			switch r {
			case '"':
				b.WriteString(`\"`)
			case '\\':
				b.WriteString(`\\`)
			case '\n':
				b.WriteString(`\n`)
			case '\t':
				b.WriteString(`\t`)
			default:
				if r < 0x20 {
					b.WriteString(`\u00`)
					b.WriteByte("0123456789abcdef"[r>>4])
					b.WriteByte("0123456789abcdef"[r&0xf])
					continue
				}
				b.WriteRune(r)
			}
		}
		b.WriteByte('"')
	}
	b.WriteByte(']')
	return b.String()
}

// corpusVolatile are the texts a recording cannot repeat verbatim.
var corpusVolatile = []struct {
	name string
	re   *regexp.Regexp
	with string
}{
	// The daemon's request id: the hex id at its start, and the "REQ" tail
	// when a record quotes a line's length.
	{"request id", regexp.MustCompile(`\b[0-9a-f]{12}\b`), "<request-id>"},
	// A path under the test's temp directory (Go names it after the test).
	{"temp path", regexp.MustCompile(`/tmp/[^\s":]*`), "<tmp>"},
	// The audit record a refusal is logged as, on the request's stderr.
	{"pid", regexp.MustCompile(`(pid=)\d+`), "${1}<pid>"},
	{"time", regexp.MustCompile(`\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d+)?([+-]\d\d:\d\d|Z)`), "<time>"},
	{"duration", regexp.MustCompile(`[0-9]+(\.[0-9]+)?(ns|µs|ms|s)\b`), "<duration>"},
}

// corpusNormalize applies corpusVolatile to S, in order.
func corpusNormalize(s string) string {
	for _, v := range corpusVolatile {
		s = v.re.ReplaceAllString(s, v.with)
	}
	return s
}

// corpusText renders one case's result in its golden's format: one field per
// line, "key: value" for a one-line value, "key: |" and two-space indented
// lines for a multi-line one. Every value is normalized (corpusNormalize).
func corpusText(c corpusCase, r corpusResult) string {
	var b strings.Builder
	field := func(key, value string) {
		lines := strings.Split(strings.TrimSuffix(corpusNormalize(value), "\n"), "\n")
		switch {
		case len(lines) == 1:
			b.WriteString(key + ": " + lines[0] + "\n")
		default:
			b.WriteString(key + ": |\n")
			for _, l := range lines {
				b.WriteString("  " + l + "\n")
			}
		}
	}
	field("argv", strings.Join(c.argv, " "))
	descriptors := append([]string{"stdin", "stdout", "stderr"}, c.extra...)
	field("descriptors", strings.Join(descriptors, " "))
	field("quiet", strconv.FormatBool(c.quiet))
	if r.reply.Request != "" {
		field("reply.request", "<request-id>")
	}
	field("reply.exit", strconv.Itoa(r.reply.Exit))
	field("reply.error", r.reply.Error)
	if r.reply.FolderHead != nil {
		field("reply.folder_head", strings.Join(r.reply.FolderHead, " "))
	}
	field("stdout", r.stdout)
	field("stderr", r.stderr)
	return b.String()
}

// TestProtocolCorpus runs every case against one daemon and compares it with
// tests/protocol/<case>.golden; PROTOCOL_CORPUS_UPDATE=1 writes them.
func TestProtocolCorpus(t *testing.T) {
	update := os.Getenv(corpusUpdateVar) != ""
	seen := map[string]bool{}
	for _, c := range corpusCases() {
		if seen[c.name] {
			t.Fatalf("case %q is declared twice", c.name)
		}
		seen[c.name] = true
	}
	d := startCorpusDaemon(t, t.TempDir())
	for _, c := range corpusCases() {
		c := c
		t.Run(c.name, func(t *testing.T) {
			got := corpusText(c, d.run(t, c))
			path := filepath.Join(corpusDir, c.name+".golden")
			if update {
				if err := os.MkdirAll(corpusDir, 0755); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(path, []byte(got), 0644); err != nil {
					t.Fatal(err)
				}
				return
			}
			want, err := os.ReadFile(path)
			if err != nil {
				t.Fatalf("%v (regenerate the goldens with %s=1)", err, corpusUpdateVar)
			}
			if string(want) != got {
				t.Fatalf("%s differs from %s (regenerate with %s=1 if the change is intended)\ngot:\n%s", c.name, path, corpusUpdateVar, got)
			}
		})
	}
}
