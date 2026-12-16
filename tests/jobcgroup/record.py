#!/usr/bin/env python3
"""Record real-cgroup setupJobCgroups observations in transient user scopes.

No path is redirected: Go and C++ read /proc/self/cgroup and /sys/fs/cgroup.
`systemd-run --user --scope` owns the scope each child mutates, so this recorder
never writes a caller's cgroup.  The host coordinator records the golden: this
sandbox cannot create user scopes.  Cases requiring an artificial filesystem
(memory.max EACCES and no cgroup v2) are deliberately not claimed here because
Go has no mechanism for producing them safely.
"""
import uuid
import argparse
import json
import os
from pathlib import Path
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
  service := selfCgroup()
  if filepath.Base(service) == "daemon" { service = filepath.Dir(service) }
  observed := []string{"cgroup.subtree_control", "memory.max", "daemon/cgroup.procs", "daemon/memory.max", "daemon/memory.swap.max"}
  snapshot := func() map[string]string { values := map[string]string{}; for _, name := range observed {
    if b, e := os.ReadFile(filepath.Join(service, name)); e == nil { values[name] = string(b) }
  }; return values }
  prior := snapshot()
  got := setupJobCgroups()
  if got.err == nil { _ = limitDaemonLeaf(got.service, 4 << 20) }
  after, _ := os.ReadFile("/proc/self/cgroup")
  rec := map[string]any{"before":before,"after":strings.TrimSpace(string(after)),"service":got.service,"error":"","before_values":prior,"after_values":snapshot()}
  if got.err != nil { rec["error"] = got.err.Error() }
  if got.service != "" {
    names, _ := os.ReadDir(got.service); var files []string
    for _, n := range names { files = append(files, n.Name()) }; sort.Strings(files); rec["files"] = files
  }
  b, e := json.Marshal(rec); if e != nil { t.Fatal(e) }
  if e = os.WriteFile(out, append(b, '\n'), 0600); e != nil { t.Fatal(e) }
}
'''

def run(cmd, env, cwd=None):
    return subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, cwd=cwd)

def in_scope(command, delegated, no_memory, env):
    scope = ["systemd-run", "--user", "--scope", "--quiet", f"--unit=jobcgroup-record-{uuid.uuid4().hex[:12]}"]
    if delegated or no_memory:
        scope += ["-p", "Delegate=yes"]
    if no_memory:
        # This shell is inside the transient scope it owns. It moves itself into
        # a child before exec; the parent has not enabled +memory, so the child
        # lacks memory in cgroup.controllers without touching any outer cgroup.
        # systemd consumes $$ in ExecStart; $$$$ hands shell its own $$ PID.
        command = ["sh", "-c", "cg=/sys/fs/cgroup$(cut -d: -f3 /proc/self/cgroup); mkdir \"$cg/nomem\"; printf '%s\\n' \"$$$$\" > \"$cg/nomem/cgroup.procs\"; exec \"$@\"", "sh", *command]
    return run(scope + command, env)

def main():
    p = argparse.ArgumentParser()
    p.add_argument("--side", choices=("go", "cpp"), required=True)
    p.add_argument("--delegate", action="store_true")
    p.add_argument("--no-memory", action="store_true",
                   help="run below a child whose parent has not enabled +memory")
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--cpp-test")
    a = p.parse_args()
    a.output.parent.mkdir(parents=True, exist_ok=True)
    env = os.environ | {"JOBCGROUP_RECORD": str(a.output), "JOBCGROUP_TRANSIENT_SCOPE": "1"}
    if a.side == "go":
        scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH", str(Path.home() / "scratch"))
        with tempfile.TemporaryDirectory(dir=scratch) as d:
            work = Path(d)
            added_test = work / "jobcgroup_recorder_test.go"
            overlay = work / "overlay.json"
            binary = work / "jobcgroup.test"
            added_test.write_text(GO_TEST)
            # The overlay adds a test to the actual module package without
            # copying its source outside go.mod.  Build before systemd-run, so
            # the scope contains only the test binary that performs setup.
            overlay.write_text(json.dumps({"Replace": {
                str(ENGINE / "jobcgroup_recorder_test.go"): str(added_test),
            }}))
            built = run(["go", "test", "-c", "-overlay", str(overlay), "-o", str(binary), "./internal/engine"],
                        env | {"GO111MODULE": "on"}, ROOT)
            if built.returncode:
                sys.stderr.write(built.stderr); sys.stderr.write(built.stdout); return built.returncode
            # engine TestMain otherwise re-execs the test binary into its own
            # MemoryMax=8G scope, escaping the scope this recorder created.
            r = in_scope([str(binary), "-test.run=^TestJobCgroupRecorder$", "-test.count=1"],
                         a.delegate, a.no_memory, env | {"BS_TEST_MEMORY_CAPPED": "1"})
    else:
        if not a.cpp_test: p.error("--cpp-test is required for C++")
        r = in_scope([a.cpp_test, "--gtest_filter=JobCgroup.RealScopeRecorder"],
                     a.delegate, a.no_memory, env)
    if r.returncode:
        sys.stderr.write(r.stderr); sys.stderr.write(r.stdout); return r.returncode
    return 0
if __name__ == "__main__": raise SystemExit(main())
