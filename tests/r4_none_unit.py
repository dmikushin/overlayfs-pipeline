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


def listing(root):
    return sorted((str(p.relative_to(root)), p.is_dir(), p.stat().st_ino if p.is_file() else 0) for p in Path(root).rglob('*'))


def test_keep_old_lower():
    """Client.keep_old_lower is rerun by commit (recover_import -> expose ->
    commit after phase mounted). Killed inside link_tree and at its rename,
    the rerun ends with old-lower a complete hard-linked copy and no .tmp."""
    lower = DIR / 'lower'
    (lower / 'd' / 'e').mkdir(parents=True)
    for i in range(20):
        (lower / 'd' / f'f{i}').write_text(str(i))
    (lower / 'd' / 'e' / 'g').write_text('g')
    os.symlink('d/f1', lower / 'link')
    fake = (f'class S: upper_dir = staticmethod(lambda n: {str(DIR / "uppers")!r} + "/" + n)\n'
            f'j = {{"name": "w", "old_lower": {str(lower)!r}}}\n'
            f'os.makedirs({str(DIR / "uppers" / "w.import")!r}, exist_ok=True)\n')
    dst = DIR / 'uppers' / 'w.import' / 'old-lower'
    kills = {'link_tree, after 7 links': 'n = [0]\nreal = os.link\n'
             'def link(*a, **k):\n    n[0] += 1\n    if n[0] == 8: os.kill(os.getpid(), 9)\n    return real(*a, **k)\nos.link = link\n',
             'its rename': 'os.rename = lambda *a: os.kill(os.getpid(), 9)\n'}
    for what, patch in kills.items():
        rc = child(fake + patch + 'worktree.Client.keep_old_lower(S(), j)')
        assert rc == -signal.SIGKILL, (what, rc)
        assert not dst.exists() and (DIR / 'uppers' / 'w.import' / 'old-lower.tmp').exists(), what
        for _ in range(2):
            assert child(fake + 'worktree.Client.keep_old_lower(S(), j)') == 0
            assert listing(dst) == listing(lower), what
            assert not (DIR / 'uppers' / 'w.import' / 'old-lower.tmp').exists(), what
        subprocess.run(['rm', '-rf', str(dst)], check=True)
        print(f'PASS: keep_old_lower killed in {what}: the rerun removes the partial .tmp and keeps a complete hard-linked copy')


def test_mount_legacy():
    """Client.mount_legacy (unimport, its recovery) puts the kept copy back
    when the old tool's gc deleted the old lower, then marks it complete.
    Killed between the rename and the marker, the rerun marks it (before, the
    lower stayed without its .complete marker for good)."""
    base = DIR / 'ml'
    lower, kept = base / 'lowers' / 'abc', base / 'w.import' / 'old-lower'
    kept.mkdir(parents=True)
    (kept / 'f').write_text('f')
    lower.parent.mkdir(parents=True)
    fake = ('class S:\n'
            '    fuse_selftest = lambda self: "fuse"\n'
            '    tree_listing = staticmethod(lambda p: None)\n'
            '    audit = lambda self, *a, **k: None\n'
            'worktree.run_fuse = lambda *a, **k: print("mounted", a[1])\n'
            f'j = {{"name": "w", "old_lower": {str(lower)!r}, "old_lower_kept": {str(kept)!r}, '
            f'"old_upper": {str(base / "old" / "upper")!r}, "old_work": {str(base / "old" / "work")!r}}}\n')
    rc = child(fake + 'worktree.write_json = lambda *a, **k: os.kill(os.getpid(), 9)\n'
               f'worktree.Client.mount_legacy(S(), j, {str(base / "wt")!r})')
    assert rc == -signal.SIGKILL, rc
    assert lower.is_dir() and not kept.exists() and not Path(str(lower) + '.complete').exists()
    for _ in range(2):
        assert child(fake + f'worktree.Client.mount_legacy(S(), j, {str(base / "wt")!r})') == 0
        assert (lower / 'f').read_text() == 'f' and Path(str(lower) + '.complete').exists()
    print('PASS: mount_legacy killed between putting the copy back and its marker: the rerun writes the marker and mounts')


def test_drop_lockfile():
    """Chain.drop_lockfile killed between removing .alive and .busy: the
    rerun (op_unregister rerun whole) removes the rest and says removed."""
    root = DIR / 'chain'
    (root / 'locks').mkdir(parents=True)
    lock = root / 'locks' / '1000-n.lock'
    for suffix in ('.alive', '.busy'):
        Path(str(lock) + suffix).touch()
    fake = f'class S:\n    root = {str(root)!r}\n    uid = 1000\n'
    rc = child(fake + 'n = [0]\nreal = os.remove\n'
               'def rm(p):\n    n[0] += 1\n    real(p)\n    if n[0] == 1: os.kill(os.getpid(), 9)\nos.remove = rm\n'
               'worktree.Chain.drop_lockfile(S(), "n")')
    assert rc == -signal.SIGKILL, rc
    assert sorted(p.name for p in lock.parent.iterdir()) == ['1000-n.lock.busy'], sorted(lock.parent.iterdir())
    for want in ('removed', None):  # the rerun removes the rest; one more is a no-op
        assert child(fake + f'assert worktree.Chain.drop_lockfile(S(), "n") == {want!r}') == 0, want
        assert not any(lock.parent.iterdir())
    print('PASS: drop_lockfile killed between its removals: the rerun removes the .busy left')


def test_settle_adopt():
    """Client.settle_adopt (slice folder-r4) is rerun by settle while the 'adopting' journal exists, and the
    journal goes last. Killed inside its rmtree of the adopt work dir and before the journal's removal, the
    rerun (service state absent: roll back) ends with no work dir and no journal."""
    uppers = DIR / 'adopt-uppers'
    work, journal = uppers / '.adopt-w', uppers / 'w.adopting.json'
    fake = (f'class S:\n    uppers = {str(uppers)!r}\n'
            '    op_journal = worktree.Client.op_journal\n    adopt_work_dir = worktree.Client.adopt_work_dir\n'
            '    adopt_state = lambda self, fid: {"state": "absent"}\n    wt_path = lambda self, n: "/nonexistent"\n'
            '    mount_state = lambda self, wt: "mounted"\n    meta = lambda self, n: None\n'
            'j = {"folder": "f1"}\n')
    kills = {'rmtree, after 5 unlinks': 'n = [0]\nreal = os.unlink\n'
             'def unlink(*a, **k):\n    n[0] += 1\n    if n[0] == 6: os.kill(os.getpid(), 9)\n    return real(*a, **k)\nos.unlink = unlink\n',
             'the journal removal': 'os.remove = lambda *a: os.kill(os.getpid(), 9)\n'}
    for what, patch in kills.items():
        (work / 'd').mkdir(parents=True)
        for i in range(20):
            (work / 'd' / f'f{i}').write_text(str(i))
        journal.write_text('{"folder": "f1"}')
        rc = child(fake + patch + 'worktree.Client.settle_adopt(S(), "w", j)')
        assert rc == -signal.SIGKILL, (what, rc)
        assert journal.exists(), what
        assert child(fake + 'assert worktree.Client.settle_adopt(S(), "w", j) == "rolled back"') == 0, what
        assert not work.exists() and not journal.exists(), (what, list(uppers.iterdir()))
        print(f'PASS: settle_adopt killed in {what}: the journal stayed, the rerun rolled back, nothing left')


for name, fn in list(globals().items()):
    if name.startswith('test_'):
        fn()
