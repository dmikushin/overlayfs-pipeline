#!/usr/bin/env python3
"""ensure_measure.py SOURCE_REPO BASES_FILE [--ref REF] -- the serial phase of an import: ensuring its bases.

Builds the chains of the given bases (one commit id per line) the way
`worktree import` does before its worker pool: newest first along REF's
first-parent line (default refs/heads/main), with worktree.py's service side,
in a disposable /dev/shm/wt-ensure-* directory whose canonical repository
borrows SOURCE_REPO's objects (alternates; SOURCE_REPO is only read). One JSON
line per base (seconds, layers, bytes) and a summary; everything is removed.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, here)
import worktree  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument('source')
ap.add_argument('bases')
ap.add_argument('--ref', default='refs/heads/main')
args = ap.parse_args()
src = os.path.abspath(args.source)
root = tempfile.mkdtemp(prefix='wt-ensure-', dir='/dev/shm')
try:
    canon = f'{root}/p.git'
    subprocess.run(['git', 'init', '-q', '--bare', canon], check=True)
    objects = os.path.join(src, '.git', 'objects') if os.path.isdir(os.path.join(src, '.git')) else os.path.join(src, 'objects')
    with open(f'{canon}/objects/info/alternates', 'w') as f:
        f.write(objects + '\n')
    tip = subprocess.run(['git', '-C', src, 'rev-parse', args.ref], capture_output=True, text=True, check=True).stdout.strip()
    subprocess.run(['git', '-C', canon, 'update-ref', 'refs/heads/published', tip], check=True)
    line = subprocess.run(['git', '-C', canon, 'rev-list', '--first-parent', tip], capture_output=True, text=True,
                          check=True).stdout.split()
    pos = {o: i for i, o in enumerate(line)}
    bases = [b for b in open(args.bases).read().split() if b]
    missing = [b for b in bases if b not in pos]
    bases = sorted((b for b in bases if b in pos), key=lambda b: pos[b])
    c = worktree.Chain(dict(WTP_PROJECT='p', WTP_REPO=canon, WTP_REF='refs/heads/published', WTP_LAYERS=f'{root}/layers',
                            WTP_ROOT=root, WTP_NAME='w-{name}', WTP_QUOTA='0', WTP_PEER_UID=str(os.getuid()),
                            WTP_MIN_FREE='0', WTP_LOCK_TIMEOUT='60'))
    t_all = time.monotonic()
    for b in bases:
        t0 = time.monotonic()
        cid, chain = c.ensure(b)
        top = c.layer_record(chain['layers'][-1])
        print(json.dumps({'base': b[:12], 'line_pos': pos[b], 'seconds': round(time.monotonic() - t0, 1),
                          'depth': len(chain['layers']), 'top': chain['layers'][-1].split('-')[0],
                          'top_bytes': top['bytes']}), flush=True)
    total = time.monotonic() - t_all
    layers = [e for e in os.listdir(f'{root}/layers/layers') if e.endswith('.json')]
    recs = [json.load(open(f'{root}/layers/layers/{e}')) for e in layers]
    print(json.dumps({'bases': len(bases), 'not_on_line': len(missing), 'seconds_total': round(total, 1),
                      'flat_exports': sum(1 for r in recs if r['name'].startswith('base-')),
                      'deltas': sum(1 for r in recs if r['name'].startswith('delta-')),
                      'lower_bytes': sum(r['bytes'] for r in recs)}), flush=True)
finally:
    shutil.rmtree(root, ignore_errors=True)
