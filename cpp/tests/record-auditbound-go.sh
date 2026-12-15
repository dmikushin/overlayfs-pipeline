#!/bin/sh
# Records Go auditbound behavior without modifying internal/engine.
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
scratch=${OVERLAYFS_PIPELINE_SCRATCH:?set OVERLAYFS_PIPELINE_SCRATCH}
work="$scratch/auditbound-go-recorder"
rm -rf "$work"
mkdir -p "$work/internal"
cp -a "$repo/internal/engine" "$work/internal/engine"
cp "$repo/go.mod" "$repo/go.sum" "$work/"
cat > "$work/internal/engine/auditbound_recorder_test.go" <<'EOF'
package engine

import (
    "fmt"
    "os"
    "syscall"
    "testing"
    "time"
)

func TestRecordAuditBound(t *testing.T) {
    cfg := auditFixture(t)
    sink := newAuditSink(cfg)
    sink.appendOnce([]string{"{\"msg\":\"normal\"}\n"}, nil)
    normal, err := os.ReadFile(cfg.LogFile)
    if err != nil { t.Fatal(err) }
    sink.Close()
    if err := os.Remove(cfg.LogFile); err != nil { t.Fatal(err) }
    if err := syscall.Mkfifo(cfg.LogFile, 0600); err != nil { t.Fatal(err) }
    sink = newAuditSink(cfg)
    start := time.Now()
    verdict := sink.appendOnce([]string{"{\"msg\":\"hung\"}\n"}, nil)
    elapsed := time.Since(start)
    dropped, _ := dropCount(t, cfg)
    sink.Close()
    fmt.Printf("normal=%q\nhung=%s\ndropped=%d\nbound=%t\n", string(normal), verdict, dropped, elapsed >= time.Second && elapsed < 1500*time.Millisecond)
}
EOF
(cd "$work" && GO111MODULE=on go test ./internal/engine -run '^TestRecordAuditBound$' -v | grep '^normal=\|^hung=\|^dropped=\|^bound=')
