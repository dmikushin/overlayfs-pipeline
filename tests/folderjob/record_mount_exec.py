#!/usr/bin/env python3
"""Record the FUSE exec argv and environment of Go and C++ folder-mount.

A generated executable replaces the configured pinned fork only for this
recorder. Each mode execs it directly, and it writes its received argv and
environment to its side's JSON file before exiting. The fixture's folder record
is otherwise identical for both implementations.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def run(command, *, cwd=None, env=None):
    return subprocess.run(command, cwd=cwd, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def shim(path, output):
    path.write_text("#!/usr/bin/env python3\n"
                    "import json, os, sys\n"
                    f"open({str(output)!r}, 'w').write(json.dumps({{'argv': sys.argv, 'env': dict(sorted(os.environ.items()))}}, sort_keys=True) + '\\n')\n")
    path.chmod(0o700)


def fixture(work, output):
    state = work / "state"
    store = work / "root" / "folders" / "fm"
    for directory in (state / "folders", store / "upper", store / "work", store / "trash", work / "lower", work / "mount"):
        directory.mkdir(parents=True, exist_ok=True)
    fuse = work / "record-fuse"
    shim(fuse, output)
    record = {"id": "fm", "project": "p", "owner_uid": os.getuid(), "owner_gid": os.getgid(), "kind": "overlay",
              "generation": "p.1.overlay-fixture", "lowers": [str(work / "lower")], "view": "folder-fm", "views": 1,
              "mount": str(work / "mount"), "parent": str(work / "parent"), "path_in_container": "/workspace",
              "store": str(store), "max_upper_bytes": 1048576, "trash_max_bytes": 1048576,
              "created": "2026-12-16T00:00:00Z"}
    (state / "folders" / "fm.json").write_text(json.dumps(record) + "\n")
    config = {"root": str(work / "root"), "socket": str(work / "run" / "control.sock"), "state": str(state),
              "view": str(work / "view"), "control": str(work / "run" / "control.sock"), "projects": str(work / "projects"),
              "fuse_overlayfs": str(fuse), "project_paths": [str(work)], "log_max_bytes": 4096, "log_keep": 1,
              "checkpoint_depth": 2, "user_quota": "off", "maintenance_every": 1, "lock_timeout_seconds": 1,
              "publication_wait_seconds": 1, "max_clients": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1,
              "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1}
    config_path = work / "config.json"
    config_path.write_text(json.dumps(config) + "\n")
    return config_path


def normalized(record, root):
    root = str(root)
    value = json.loads(record.read_text())
    value["argv"] = [word.replace(root, "<work>") for word in value["argv"]]
    value["env"] = {key: val.replace(root, "<work>") for key, val in value["env"].items()}
    return value


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cpp", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(os.environ.get("OVERLAYFS_PIPELINE_SCRATCH", Path.home() / "scratch"))
    with tempfile.TemporaryDirectory(prefix="foldermount-exec-", dir=scratch) as raw:
        work = Path(raw)
        go = work / "workspaced"
        built = run(["go", "-C", str(ROOT), "build", "-o", str(go), "./cmd/workspaced"],
                    env=os.environ | {"GO111MODULE": "on"})
        if built.returncode:
            raise SystemExit("build Go workspaced failed:\n" + built.stderr)
        go_output, cpp_output = work / "go.json", work / "cpp.json"
        go_config = fixture(work / "go", go_output)
        cpp_config = fixture(work / "cpp", cpp_output)
        for binary, config, side_output in ((go, go_config, go_output), (args.cpp, cpp_config, cpp_output)):
            observed = run([str(binary), "folder-mount", "-config", str(config), "-id", "fm"])
            if observed.returncode or observed.stdout or observed.stderr:
                raise SystemExit(f"{binary} folder-mount exit={observed.returncode} stdout={observed.stdout!r} stderr={observed.stderr!r}")
            if not side_output.exists():
                raise SystemExit(f"{binary} did not exec the recording shim")
        go_record = normalized(go_output, work / "go")
        cpp_record = normalized(cpp_output, work / "cpp")
        args.output.write_text(json.dumps({"go": go_record, "cpp": cpp_record}, sort_keys=True) + "\n")
        if go_record != cpp_record:
            raise SystemExit("folder-mount exec argv/env differs from Go")


if __name__ == "__main__":
    main()
