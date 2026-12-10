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

// A rejected landing: the cause is the verify's verdict and last line, not
// the relayed exit statuses every process of the request repeats.
func TestSummarizeRejected(t *testing.T) {
	s := summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"client request started","op":"daemon","request":"abcdefabcdef","peer_uid":1000,"peer_pid":7,"argv":["land","-project","p"]}`,
		`{"time":"t2","msg":"attempt","op":"train","invocation":"i1","train":"p","ticket":3,"n":1,"base":"b"}`,
		`{"time":"t3","level":"WARN","msg":"rejected","op":"train","invocation":"i1","train":"p","ticket":3,"base":"b","candidate":"c","error":"exit status 1","verify_last_line":"cover: no"}`,
		`{"time":"t4","level":"ERROR","msg":"exit status 1","op":"land","invocation":"i2"}`,
		`{"time":"t5","msg":"client request finished","op":"daemon","request":"abcdefabcdef","exit":1}`), nil)
	if s.outcome != "rejected (exit 1)" || s.cause != "verify failed (exit status 1): cover: no" || s.ticket != "p:3" ||
		s.candidate != "c" || s.who != "uid 1000 pid 7" || s.phase != "verify" {
		t.Fatalf("%+v", s)
	}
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
		`{"time":"t1","msg":"build cancelled (base invalidated by the landing in front)","op":"train"}`,
		`{"time":"t2","msg":"client hung up; terminating its command","event":"client_gone","op":"daemon"}`), nil)
	if s.outcome != "cancelled: client gone during rebuild" {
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

// exec's positional arguments of 4+ bytes (not flags) are secrets; 1-3 byte
// ones, flags, exec's own flag values and a land's targets are not.
func TestRequestSecrets(t *testing.T) {
	got := requestSecrets([]string{"exec", "-project", "myproject", "--", "sh", "-c", "echo s3cr", "abc", "tok\"en"})
	want := map[int]string{6: "echo s3cr", 8: "tok\"en"}
	if fmt.Sprint(got) != fmt.Sprint(want) {
		t.Fatal(got)
	}
	if got := requestSecrets([]string{"land", "-project", "p", strings.Repeat("a", 40), "src/a.c"}); len(got) != 0 {
		t.Fatal(got)
	}
	// Redaction works on decoded text: a quote inside an argument matches.
	rec := records(t, `{"msg":"failed: tok\"en","n":["tok\"en"]}`)[0]
	redactValue(rec.fields, argRedactor([]string{"exec", "--", "tok\"en"}))
	if data, _ := json.Marshal(rec.fields); strings.Contains(string(data), "tok") {
		t.Fatal(string(data))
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
	// An argument equal to a word of the engine's own fields leaves them
	// intact; free text is still redacted (X-3).
	var plain strings.Builder
	hid := &redactingHandler{inner: slog.NewJSONHandler(&plain, nil), sink: &argvSink{}, hide: argRedactor([]string{"exec", "--", "build", "snapshotter"})}
	slog.New(hid).With("component", componentName, "snapshot", "p.1.git-x").Info("build failed", "error", "snapshotter said no")
	if !strings.Contains(plain.String(), `"component":"build-snapshotter"`) || strings.Contains(plain.String(), "said") && strings.Contains(plain.String(), `"error":"snapshotter`) {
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
