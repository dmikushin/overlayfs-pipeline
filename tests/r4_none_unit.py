#!/usr/bin/env python3
"""R4 (slice r4-none): kill-and-rerun tests of worktree.py functions that need
no service. Each kills a real child process (SIGKILL) inside the function,
then reruns it and checks the end state. Usage: python3 tests/r4_none_unit.py DIR
(DIR: an empty scratch directory)."""
import os
import signal
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
DIR = Path(sys.argv[1])


def child(code):
    """Run CODE in a child with worktree imported; returns its exit status."""
    prog = f'import sys, os\nsys.path.insert(0, {str(HERE)!r})\nimport worktree\n{code}'
    return subprocess.run([sys.executable, '-c', prog]).returncode


def test_write_json_text():
    unit = DIR / 'systemd' / 'x.service'
    unit.parent.mkdir(parents=True)
    # Killed between the temporary's write and the rename, as a kill there would.
    rc = child(f'os.rename = lambda *a: os.kill(os.getpid(), 9)\nworktree.write_json_text({str(unit)!r}, "old")')
    assert rc == -signal.SIGKILL, rc
    left = list(unit.parent.glob('x.service.tmp-*'))
    assert len(left) == 1 and not unit.exists(), left
    # A temporary of a live writer (this process) stays.
    live = unit.parent / f'x.service.tmp-{os.getpid()}'
    live.write_text('live')
    for _ in range(2):
        assert child(f'worktree.write_json_text({str(unit)!r}, "new")') == 0
        assert unit.read_text() == 'new'
        assert sorted(unit.parent.iterdir()) == sorted([unit, live]), sorted(unit.parent.iterdir())
    live.unlink()
    print('PASS: write_json_text killed before its rename: the rerun removes the dead temporary, keeps a live one, writes the unit')


for name, fn in list(globals().items()):
    if name.startswith('test_'):
        fn()
