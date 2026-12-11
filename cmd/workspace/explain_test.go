package main

import (
	"encoding/json"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"unicode/utf8"
)

func records(t *testing.T, lines ...string) []auditRecord {
	var out []auditRecord
	for _, l := range lines {
		var f map[string]any
		if err := json.Unmarshal([]byte(l), &f); err != nil {
			t.Fatal(err)
		}
		out = append(out, auditRecord{raw: l, fields: f})
	}
	return out
}

// A client that left: the cause says so (review E-5).
func TestSummarizeClientGone(t *testing.T) {
	s := summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"client request started","op":"daemon","argv":["land","-project","p"]}`,
		`{"time":"t2","msg":"client hung up; terminating its command","event":"client_gone","op":"daemon"}`,
		`{"time":"t3","msg":"client request finished","op":"daemon","exit":1}`), nil)
	if s.outcome != "cancelled: client gone (exit 1)" || !strings.Contains(s.cause, "client went away") {
		t.Fatalf("%+v", s)
	}
	s = summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"build cancelled","op":"run"}`,
		`{"time":"t2","msg":"client hung up; terminating its command","event":"client_gone","op":"daemon"}`), nil)
	if s.outcome != "cancelled: client gone during build" {
		t.Fatalf("%+v", s)
	}
}

// Command lines are summarized unless -full-argv; -full-argv cuts long
// arguments on rune boundaries (valid UTF-8).
func TestCommandRedaction(t *testing.T) {
	argv := []string{"exec", "-project", "p", "--", "curl", "-H", "token=SECRET"}
	if got := command(argv, false); strings.Contains(got, "SECRET") || !strings.HasPrefix(got, "exec -project p (6 arguments") {
		t.Fatal(got)
	}
	long := strings.Repeat("é", 150) // 300 bytes of 2-byte runes
	got := command([]string{"exec", "x" + long}, true)
	if !utf8.ValidString(got) || !strings.Contains(got, "more bytes)") || strings.Contains(got, long) {
		t.Fatal(got)
	}
	r := records(t, `{"msg":"m","argv":["exec","--","SECRET"],"args":["--exec","SECRET"]}`)[0]
	if got := redactRecord(r, false, nil); strings.Contains(got, "SECRET") {
		t.Fatal(got)
	}
}

// dedentArgv hides an exec's positionals of 4+ bytes (not flags), as an
// earlier release logged them; 1-3 byte ones and exec's own flag values are
// kept, and so is a current request's argv (a folder's paths after --).
func TestDedentArgv(t *testing.T) {
	exec := []string{"exec", "-project", "myproject", "--", "sh", "-c", "echo s3cr"}
	got := dedentArgv(exec).Replace(`say "echo s3cr", not abc nor myproject`)
	if want := `say "<arg>", not abc nor myproject`; got != want {
		t.Fatalf("%q, want %q", got, want)
	}
	if got := dedentArgv([]string{"folder", "-op", "undelete", "-id", "w1", "--", "src/a.c"}).Replace("src/a.c"); got != "src/a.c" {
		t.Fatal(got)
	}
}

// The redacting handler writes only the summary into the audit log and the
// full argv into the service-only sink, under one ref.
func TestRedactingHandler(t *testing.T) {
	dir := t.TempDir()
	var audit strings.Builder
	side, err := os.Create(filepath.Join(dir, "argv.jsonl"))
	if err != nil {
		t.Fatal(err)
	}
	sink := &auditBounded{argvOut: side}
	h := &redactingHandler{inner: slog.NewJSONHandler(&audit, nil), sink: &argvSink{sink: sink}}
	slog.New(h).With("argv", []string{"exec", "-project", "p", "--", "printf", "SECRET9"}).Info("started")
	sink.flushArgvForTest()
	side.Close()
	if strings.Contains(audit.String(), "SECRET9") || !strings.Contains(audit.String(), `"command":"exec"`) {
		t.Fatal(audit.String())
	}
	// The engine's own fields and free text are not rewritten by the
	// handler: only argv/args are (redactedArgv).
	var plain strings.Builder
	hid := &redactingHandler{inner: slog.NewJSONHandler(&plain, nil), sink: &argvSink{}}
	slog.New(hid).With("component", componentName, "snapshot", "p.1.git-x").Info("build failed", "error", "snapshotter said no")
	if !strings.Contains(plain.String(), `"component":"build-snapshotter"`) || !strings.Contains(plain.String(), `"error":"snapshotter said no"`) {
		t.Fatal(plain.String())
	}
	cfg := &Config{LogFile: filepath.Join(dir, "audit.jsonl"), LogKeep: 1}
	os.Rename(filepath.Join(dir, "argv.jsonl"), argvFile(cfg))
	full, err := fullArgv(cfg)
	rec := records(t, strings.TrimSpace(audit.String()))[0]
	if words, _ := recordArgv(rec, "argv", full); err != nil || len(words) != 6 || words[5] != "SECRET9" {
		t.Fatal(words, err)
	}
}

func TestSummarizeUnfinished(t *testing.T) {
	s := summarize("abcdefabcdef", records(t, `{"time":"t1","msg":"client request started","op":"daemon"}`), nil)
	if !strings.HasPrefix(s.outcome, "unfinished") {
		t.Fatalf("%+v", s)
	}
}

// Transcripts stay within the byte bound and the file-count bound.
func TestPruneTranscripts(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{LogFile: filepath.Join(dir, "audit.jsonl"), LogMaxBytes: 100, LogKeep: 2}
	if err := os.MkdirAll(requestsDir(cfg), 0750); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 5; i++ {
		os.WriteFile(filepath.Join(requestsDir(cfg), fmt.Sprintf("%012d.log", i)), make([]byte, 60), 0640)
	}
	pruneTranscripts(cfg)
	left, _ := os.ReadDir(requestsDir(cfg))
	if len(left) != 3 {
		t.Fatalf("byte bound 200: %d files of 60 bytes left, want 3", len(left))
	}
	cfg.LogMaxBytes = 1 << 30
	for i := 0; i < maxTranscripts+3; i++ {
		os.WriteFile(filepath.Join(requestsDir(cfg), fmt.Sprintf("x%011d.log", i)), nil, 0640)
	}
	pruneTranscripts(cfg)
	left, _ = os.ReadDir(requestsDir(cfg))
	if len(left) != maxTranscripts-1 {
		t.Fatalf("count bound: %d files left, want %d", len(left), maxTranscripts-1)
	}
}

// dedentArgv replaces in the notes of explain (the cause, a snapshot's log)
// the free text of an exec request written by an earlier release: its
// positionals, its command's included (negative control x4_raw_text_redaction
// ran on explain_redaction_and_history, which went with 74cd3ca; an audit log
// of an earlier release still holds exec records explain reads). Identifier
// fields are never rewritten, and a current request's argv is never the
// subject (none of its arguments is free text).
func TestExplainDedentsOldExecText(t *testing.T) {
	recs := records(t,
		`{"msg":"client request started","op":"daemon","argv":["exec","-project","p","--","sh","-c","echo s3cret"]}`,
		`{"msg":"failed: echo s3cret","error":"exit 1 after echo s3cret","op":"run","project":"echo s3cret","cause":"echo s3cret","snapshot":"p.1.git-x"}`)
	hide := dedentArgv(requestArgv(recs, nil))
	if !strings.Contains(hide.Replace(`last line: echo s3cret`), "<arg>") {
		t.Fatal("the notes are not dedented")
	}
	if got := hide.Replace("p.1.git-x"); got != "p.1.git-x" {
		t.Fatalf("identifier rewritten: %q", got)
	}
}
