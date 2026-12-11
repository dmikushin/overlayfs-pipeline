package engine

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// A request the retired commands (land, train, exec) left in the audit log
// keeps its place in explain and logs: the request id, the command, the
// outcome and the last error as the cause. No phase line (a build's records
// alone carry one) and none of the build's publish vocabulary.
func TestExplainLegacyRecords(t *testing.T) {
	const id = "0123456789ab"
	for _, command := range []string{"land", "train", "exec"} {
		dir := t.TempDir()
		cfg := &Config{LogFile: filepath.Join(dir, "audit.jsonl"), LogKeep: 1}
		lines := []string{
			fmt.Sprintf(`{"time":"t1","request":%q,"msg":"client request started","op":"run","argv":["%s","-project","p"]}`, id, command),
			fmt.Sprintf(`{"time":"t2","request":%q,"op":"run","level":"ERROR","msg":"%s: the remote refused the push","error":"the remote refused the push"}`, id, command),
			fmt.Sprintf(`{"time":"t3","request":%q,"msg":"client request finished","op":"daemon","exit":1}`, id),
		}
		if err := os.WriteFile(cfg.LogFile, []byte(strings.Join(lines, "\n")+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		out, err := captureClient(t, func() error { return explain(cfg, []string{id}, false) })
		if err != nil {
			t.Fatalf("%s: %v", command, err)
		}
		for _, want := range []string{"request     " + id, "command     " + command + " -project p",
			"outcome     failed (exit 1)", "cause       " + command + ": the remote refused the push"} {
			if !strings.Contains(out, want) {
				t.Fatalf("%s: explain does not show %q:\n%s", command, want, out)
			}
		}
		for _, absent := range []string{"\nphase", "\nsnapshot"} {
			if strings.Contains(out, absent) {
				t.Fatalf("%s: explain shows %q for a record that has none:\n%s", command, strings.TrimPrefix(absent, "\n"), out)
			}
		}
		logged, err := captureClient(t, func() error { return logsOfRequest(cfg, id, false) })
		if err != nil {
			t.Fatal(err)
		}
		if !strings.Contains(logged, `"request":"`+id+`"`) || !strings.Contains(logged, "the remote refused the push") {
			t.Fatalf("%s: logs does not show the request's records:\n%s", command, logged)
		}
	}
}

// captureClient runs F with clientStdout held by a fresh buffer and returns
// what F printed for its client.
func captureClient(t *testing.T, f func() error) (string, error) {
	t.Helper()
	saved := clientStdout
	buf := &lockedBuffer{}
	clientStdout = buf
	defer func() { clientStdout = saved }()
	err := f()
	return buf.buf.String(), err
}
