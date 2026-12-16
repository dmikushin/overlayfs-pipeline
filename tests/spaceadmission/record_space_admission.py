#!/usr/bin/env python3
"""Record Go's spaceLedger admission cases into tests/protocol/space-admission.golden.

The probe test (probe_test.go) is mapped into internal/engine with go test
-overlay; the repository's internal/ tree is never edited. Its expected bytes
are what Go's own spaceLedger.admit / folderCreated / dropFolder produce with
spaceloop_test.go's fakeLedger fixture.

Usage: record_space_admission.py --golden tests/protocol/space-admission.golden
"""
import argparse
import json
import os
import pathlib
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    args = parser.parse_args()
    here = pathlib.Path(__file__).resolve().parent
    repo = here.parents[1]
    golden = args.golden.resolve()
    overlay_path = golden.with_suffix(".overlay.json")
    virtual = str(repo / "internal" / "engine" / "space_admission_probe_test.go")
    overlay = {"Replace": {virtual: str(here / "probe_test.go")}}
    overlay_path.write_text(json.dumps(overlay) + "\n")
    env = os.environ | {"GO111MODULE": "on", "SPACE_ADMISSION_OUT": str(golden)}
    result = subprocess.run(
        ["go", "test", "-overlay", str(overlay_path), "./internal/engine",
         "-run", "^TestSpaceAdmissionProbe$", "-count=1"],
        cwd=repo, env=env, text=True, capture_output=True,
    )
    if result.returncode != 0:
        sys.stderr.write(result.stdout + result.stderr)
        return result.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
