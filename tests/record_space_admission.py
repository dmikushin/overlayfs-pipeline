#!/usr/bin/env python3
"""Record Go's admissionKind and spaceLedger.admit rows for the low-quota
fixture compared by cpp/tests/space_admission_test.cpp.

Copies internal/engine into a scratch directory (the repository's internal/
is never changed), adds tests/space_admission_probe/space_admission_probe_test.go,
runs that Go probe, and writes cpp/tests/goldens/space_admission_go.json.

Usage: record_space_admission.py [--verify] [--out PATH]
  --verify compares the probe output with PATH instead of writing it.
"""
import argparse
import os
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
DEFAULT_OUT = REPO / "cpp" / "tests" / "goldens" / "space_admission_go.json"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--out", default=str(DEFAULT_OUT))
    args = parser.parse_args()
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch:
        raise SystemExit("record_space_admission.py: OVERLAYFS_PIPELINE_SCRATCH is required")
    work = pathlib.Path(scratch) / "space_admission_record"
    engine_copy = work / "engine-copy"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    shutil.copytree(REPO / "internal" / "engine", engine_copy)
    for name in ("go.mod", "go.sum"):
        shutil.copyfile(REPO / name, work / name)
    shutil.copyfile(HERE / "space_admission_probe" / "space_admission_probe_test.go",
                    engine_copy / "space_admission_probe_test.go")
    rows = work / "space_admission_go.json"
    env = dict(os.environ, GO111MODULE="on", GOPROXY="off", SPACE_ADMISSION_OUT=str(rows))
    run = subprocess.run(["go", "test", "-tags", "testhooks", "-count=1", "-v",
                          "-run", "^TestSpaceAdmissionProbe$", "./engine-copy"],
                         cwd=work, env=env, text=True, capture_output=True)
    (work / "go-test.log").write_text(run.stdout + run.stderr)
    if run.returncode != 0:
        raise SystemExit("record_space_admission.py: Go probe failed:\n" + run.stdout + run.stderr)
    recorded = rows.read_text()
    if args.verify:
        out = pathlib.Path(args.out)
        if not out.is_file() or out.read_text() != recorded:
            raise SystemExit("record_space_admission.py: Go admission rows differ from " + str(out))
    else:
        out = pathlib.Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(recorded)
    shutil.rmtree(engine_copy, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
