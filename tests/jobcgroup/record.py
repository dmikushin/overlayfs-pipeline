#!/usr/bin/env python3
"""Record real-cgroup setupJobCgroups observations in transient user scopes.

No path is redirected: Go and C++ read /proc/self/cgroup and /sys/fs/cgroup.
`systemd-run --user --scope` owns the scope each child mutates, so this recorder
never writes a caller's cgroup.  The host coordinator records the golden: this
sandbox cannot create user scopes.  Cases requiring an artificial filesystem
(memory.max EACCES and no cgroup v2) are deliberately not claimed here because
Go has no mechanism for producing them safely.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ENGINE = ROOT / "internal" / "engine"

GO_TEST = r'''package engine
import (
  "encoding/json"
  "os"
  "path/filepath"
  "sort"
  "strings"
  "testing"
)
func TestJobCgroupRecorder(t *testing.T) {
  out := os.Getenv("JOBCGROUP_RECORD")
  if out == "" { t.Fatal("JOBCGROUP_RECORD is required") }
  cg, _ := os.ReadFile("/proc/self/cgroup")
  before := strings.TrimSpace(string(cg))
  got := setupJobCgroups()
  if got.err == nil { _ = limitDaemonLeaf(got.service, uint64(os.Getpid()+1)) }
  after, _ := os.ReadFile("/proc/self/cgroup")
  rec := map[string]any{"before":before,"after":strings.TrimSpace(string(after)),"service":got.service,"error":""}
  if got.err != nil { rec["error"] = got.err.Error() }
  if got.service != "" {
    names, _ := os.ReadDir(got.service); var files []string
    for _, n := range names { files = append(files, n.Name()) }; sort.Strings(files); rec["files"] = files
    for _, name := range []string{"cgroup.subtree_control", "memory.max", "daemon/cgroup.procs", "daemon/memory.max", "daemon/memory.swap.max"} {
      if b, e := os.ReadFile(filepath.Join(got.service, name)); e == nil { rec[name] = string(b) }
    }
  }
  b, e := json.Marshal(rec); if e != nil { t.Fatal(e) }
  if e = os.WriteFile(out, append(b, '\n'), 0600); e != nil { t.Fatal(e) }
}
'''

def run(cmd, env):
    return subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)

def main():
    p = argparse.ArgumentParser()
    p.add_argument("--side", choices=("go", "cpp"), required=True)
    p.add_argument("--delegate", action="store_true")
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--cpp-test")
    a = p.parse_args()
    a.output.parent.mkdir(parents=True, exist_ok=True)
    env = os.environ | {"JOBCGROUP_RECORD": str(a.output), "JOBCGROUP_TRANSIENT_SCOPE": "1"}
    if a.side == "go":
        with tempfile.TemporaryDirectory(dir=os.environ.get("OVERLAYFS_PIPELINE_SCRATCH", str(Path.home() / "scratch"))) as d:
            dst = Path(d) / "engine"
            shutil.copytree(ENGINE, dst)
            (dst / "jobcgroup_recorder_test.go").write_text(GO_TEST)
            payload = ["go", "test", "-run", "^TestJobCgroupRecorder$", "-count=1", "."]
            command = ["sh", "-c", "cd \"$1\" && shift && exec \"$@\"", "sh", str(dst), *payload]
            scope = ["systemd-run", "--user", "--scope", "--quiet"]
            if a.delegate: scope += ["-p", "Delegate=yes"]
            r = run(scope + command, env)
    else:
        if not a.cpp_test: p.error("--cpp-test is required for C++")
        scope = ["systemd-run", "--user", "--scope", "--quiet"]
        if a.delegate: scope += ["-p", "Delegate=yes"]
        r = run(scope + [a.cpp_test, "--gtest_filter=JobCgroup.RealScopeRecorder"], env)
    if r.returncode:
        sys.stderr.write(r.stderr); sys.stderr.write(r.stdout); return r.returncode
    return 0
if __name__ == "__main__": raise SystemExit(main())
