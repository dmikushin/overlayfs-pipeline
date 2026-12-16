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
    "bytes"
    "encoding/json"
    "fmt"
    "io"
    "os"
    "path/filepath"
    "strings"
    "syscall"
    "testing"
    "time"

    "golang.org/x/sys/unix"
)

func auditAppendRequestBytes(cfg *Config, records, argvs []string) []byte {
    config, err := json.Marshal(cfg)
    if err != nil { panic(err) }
    request, err := json.Marshal(auditAppendRequest{ConfigPath: cfg.path, Config: config, Records: records, Argv: argvs})
    if err != nil { panic(err) }
    return request
}

func auditAppendOutput(input []byte) (int, string, string) {
    oldIn, oldOut, oldErr := os.Stdin, os.Stdout, os.Stderr
    inR, inW, _ := os.Pipe()
    outR, outW, _ := os.Pipe()
    errR, errW, _ := os.Pipe()
    _, _ = inW.Write(input)
    _ = inW.Close()
    os.Stdin, os.Stdout, os.Stderr = inR, outW, errW
    code := auditAppendMain()
    _ = outW.Close()
    _ = errW.Close()
    os.Stdin, os.Stdout, os.Stderr = oldIn, oldOut, oldErr
    out, _ := io.ReadAll(outR)
    stderr, _ := io.ReadAll(errR)
    return code, string(out), strings.TrimSuffix(string(stderr), "\n")
}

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

    root := os.Getenv("AUDITBOUND_ROOT")
    if root == "" { t.Fatal("AUDITBOUND_ROOT is required") }
    tmpfs := filepath.Join(root, "enospc")
    if err := os.MkdirAll(tmpfs, 0700); err != nil { t.Fatal(err) }
    if err := unix.Mount("tmpfs", tmpfs, "tmpfs", 0, "size=8k"); err != nil { t.Fatal(err) }
    t.Cleanup(func() { _ = unix.Unmount(tmpfs, 0) })
    if err := os.WriteFile(filepath.Join(tmpfs, "fill"), bytes.Repeat([]byte{'x'}, 8192), 0600); err != nil { t.Fatal(err) }
    enospcCfg := *cfg
    enospcCfg.LogFile = filepath.Join(tmpfs, "audit.jsonl")
    enospcCode, enospcOut, enospcErr := auditAppendOutput(auditAppendRequestBytes(&enospcCfg, []string{"{\"m\":1}\n"}, nil))

    dirCfg := *cfg
    dirCfg.LogFile = filepath.Join(root, "argv-dir", "audit.jsonl")
    if err := os.MkdirAll(filepath.Dir(argvFile(&dirCfg)), 0700); err != nil { t.Fatal(err) }
    if err := os.Mkdir(argvFile(&dirCfg), 0700); err != nil { t.Fatal(err) }
    argvDirCode, argvDirOut, argvDirErr := auditAppendOutput(auditAppendRequestBytes(&dirCfg, nil, []string{"{\"w\":1}\n"}))

    badCode, badOut, badErr := auditAppendOutput([]byte("not json"))
    fmt.Printf("normal=%q\nhung=%s\ndropped=%d\nbound=%t\nenospc-code=%d\nenospc-out=%q\nenospc-err=%q\nargv-dir-code=%d\nargv-dir-out=%q\nargv-dir-err=%q\nbad-stdin-code=%d\nbad-stdin-out=%q\nbad-stdin-err=%q\n", string(normal), verdict, dropped, elapsed >= time.Second && elapsed < 1500*time.Millisecond, enospcCode, enospcOut, enospcErr, argvDirCode, argvDirOut, argvDirErr, badCode, badOut, badErr)
}
EOF
root="$work/auditbound-root"
mkdir -p "$root"
unshare -rm sh -c "cd '$work' && AUDITBOUND_ROOT='$root' GO111MODULE=on go test ./internal/engine -run '^TestRecordAuditBound$' -v" | sed "s#$root#<root>#g" | grep '^normal=\|^hung=\|^dropped=\|^bound=\|^enospc-\|^argv-dir-\|^bad-stdin-'
