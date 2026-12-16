#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repo"
GO111MODULE=on go test -overlay tests/rechain/merge_fallback_overlay.json ./internal/engine -run TestRecordedMergeFallback -count=1 -v |
    python3 -c 'import sys
for line in sys.stdin:
    marker = "merge_fallback_record_test.go:"
    if marker in line:
        print(line.split(marker, 1)[1].split(": ", 1)[1], end="")' > tests/rechain/merge_fallback.golden
