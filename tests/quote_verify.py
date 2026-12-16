#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import subprocess
import sys

if len(sys.argv) != 4:
    raise SystemExit("usage: quote_verify.py GO_DRIVER CPP_DRIVER CORPUS")

data = open(sys.argv[3], "rb").read()
go = subprocess.run(["go", "run", sys.argv[1]], input=data, stdout=subprocess.PIPE, check=True).stdout
cpp = subprocess.run([sys.argv[2]], input=data, stdout=subprocess.PIPE, check=True).stdout
if cpp != go:
    for number, (actual, expected) in enumerate(zip(cpp.splitlines(), go.splitlines()), 1):
        if actual != expected:
            raise SystemExit(f"quote line {number} differs\nC++: {actual!r}\nGo:  {expected!r}")
    raise SystemExit(f"quote line count differs: C++={cpp.count(b'\\n')} Go={go.count(b'\\n')}")
print(f"quote-equal={go.count(b'\\n')}/{go.count(b'\\n')}")
