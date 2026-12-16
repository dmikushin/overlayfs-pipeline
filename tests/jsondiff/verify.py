#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
import subprocess
import sys

if len(sys.argv) != 4:
    raise SystemExit("usage: verify.py DRIVER CORPUS GOLDEN")
actual = subprocess.run([sys.argv[1], sys.argv[2]], check=True, stdout=subprocess.PIPE).stdout
expected = open(sys.argv[3], "rb").read()
if actual != expected:
    for number, (left, right) in enumerate(zip(actual.splitlines(), expected.splitlines()), 1):
        if left != right:
            raise SystemExit(f"jsondiff line {number} differs\nC++: {left!r}\nGo:  {right!r}")
    raise SystemExit(f"jsondiff line count differs: C++={actual.count(b'\n')} Go={expected.count(b'\n')}")
