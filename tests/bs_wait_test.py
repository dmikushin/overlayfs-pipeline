#!/usr/bin/env python3
"""H10: worktree.py bounds its wait on a build-snapshotter child. A fake
child that prints one line and then never ends (it keeps its stdout open)
is given up after OVERLAYFS_PIPELINE_BS_WAIT_S=1: run_bs returns within 3 s
with what was printed and exit 75, and Client.svc raises Refusal naming it.
Run: python3 tests/bs_wait_test.py"""
import os
import sys
import tempfile
import time
import types

here = os.path.dirname(os.path.abspath(__file__))
os.environ['OVERLAYFS_PIPELINE_BS_WAIT_S'] = '1'
sys.path.insert(0, os.path.dirname(here))
import importlib.util
spec = importlib.util.spec_from_file_location('worktree', os.path.join(os.path.dirname(here), 'worktree.py'))
wt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wt)

work = tempfile.mkdtemp(dir=os.environ.get('TMPDIR') or '/dev/shm')
fake = os.path.join(work, 'bs')
with open(fake, 'w') as f:
    f.write('#!/bin/sh\necho \'{"partial": 1}\'\nexec sleep 1000\n')
os.chmod(fake, 0o755)
start = time.monotonic()
r = wt.run_bs([fake, 'wtchain', '-op', 'info'])
took = time.monotonic() - start
assert took < 3, f'run_bs waited {took:.1f} s at a 1 s bound'
assert r.returncode == 75 and b'{"partial": 1}' in r.stdout and b'did not end within 1 s' in r.stderr, r
c = wt.Client.__new__(wt.Client)
c.bs, c.project = fake, 'p'
try:
    c.svc('info')
    raise AssertionError('svc returned on a child that never ended')
except wt.Refusal as e:
    assert 'did not end within 1 s' in str(e), e
print(f'PASS: bs child given up after {took:.1f} s at a 1 s bound; partial output kept; svc raises Refusal')
