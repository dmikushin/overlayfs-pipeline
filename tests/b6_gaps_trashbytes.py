"""B6 slice b6-gaps, file 1 of 3: layers/*/trash-bytes/<uid>-<name>.json.

Rule: the per-worktree trash accounting file goes with the worktree's upper
and trash when the worktree is unregistered (Chain.op_unregister ->
Chain.drop_trash_bytes), and the gc sweep (Chain.op_gc ->
Chain.sweep_trash_bytes) removes the entries of names no longer registered,
plus the empty directory. On the base branch (slice-lists) nothing removes
the file: this test fails there and passes on slice-b6-gaps.

Run: python3 tests/b6_gaps_trashbytes.py
B6_TEST_SRC=<tree> overrides the checkout whose worktree.py is imported, to
run the same test against the base branch.
"""
import json
import os
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

SRC = os.environ.get('B6_TEST_SRC') or str(Path(__file__).resolve().parent.parent)
sys.path.insert(0, SRC)
import worktree as W  # noqa: E402

uid = os.getuid()
base = Path(tempfile.mkdtemp(prefix='b6gaps-tb-', dir='/dev/shm/slice-b6-gaps'))
layers = base / 'layers'
(layers / 'chains').mkdir(parents=True)
(layers / 'layers').mkdir()
repo = base / 'repo'
W.run_git(str(base), 'init', '-q', '-b', 'main', str(repo))
W.run_git(str(repo), 'commit', '-q', '--allow-empty', '-m', 'base')
oid = W.run_git(str(repo), 'rev-parse', 'HEAD').strip()
wtroot = base / 'wt'
wtroot.mkdir()
env = {'WTP_PROJECT': 'wp', 'WTP_REPO': str(repo), 'WTP_REF': 'refs/heads/published',
       'WTP_LAYERS': str(layers), 'WTP_ROOT': str(wtroot), 'WTP_NAME': 'w-{name}-src',
       'WTP_PEER_UID': str(uid), 'PATH': os.environ['PATH']}
c = W.Chain(env)
chain = 'c1'
(layers / 'chains' / f'{chain}.json').write_text(json.dumps({'oid': oid, 'layers': []}) + '\n')
entry = {'uid': uid, 'name': 'g', 'base': oid, 'chain': chain}
(layers / 'registry.json').write_text(json.dumps({f'{uid}/g': entry}) + '\n')
(layers / 'chains.inuse').write_text(json.dumps({f'{uid}/g': entry}) + '\n')

# 1. unregister takes the accounting file with it.
tb = layers / 'trash-bytes' / f'{uid}-g.json'
c.op_trashbytes(SimpleNamespace(name='g', bytes='4096'))
assert tb.exists(), f'op_trashbytes wrote no {tb}'
c.op_unregister(SimpleNamespace(name='g'))
assert not tb.exists(), f'FAIL: unregister left {tb} behind (base branch behaviour)'
print(f'PASS: op_unregister removed {tb.relative_to(layers)}')

# 2. the sweep: a kill between the report and the unregister leaves the entry
# of a name that is no longer registered; gc -apply removes it and the empty
# directory.
entry_h = {'uid': uid, 'name': 'h', 'base': oid, 'chain': chain}
(layers / 'registry.json').write_text(json.dumps({f'{uid}/h': entry_h}) + '\n')
(layers / 'chains.inuse').write_text(json.dumps({f'{uid}/h': entry_h}) + '\n')
tb2 = layers / 'trash-bytes' / f'{uid}-g.json'
tb2.parent.mkdir(parents=True, exist_ok=True)
tb2.write_text(json.dumps({'trash_bytes': 4096}) + '\n')
c.op_gc(SimpleNamespace(apply=True))
assert not tb2.exists(), f'FAIL: the gc sweep left {tb2} behind (base branch behaviour)'
assert not (layers / 'trash-bytes').exists(), 'FAIL: the gc sweep left the empty trash-bytes directory'
print('PASS: op_gc -apply removed the entry of the unregistered name and the empty directory')
print('PASS: b6-gaps file 1 (layers/*/trash-bytes/*.json reclaim)')
