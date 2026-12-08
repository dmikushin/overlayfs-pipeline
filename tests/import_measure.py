#!/usr/bin/env python3
"""import_measure.py SOURCE_REPO BS -- time and memory of importing one real-size worktree.

Everything lives in a disposable /dev/shm/wt-measure-* directory: a clone of
SOURCE_REPO sharing its objects (`git clone --shared`, which only reads the
source), a pipeline with a worktree-only project whose canonical repository
borrows the same objects (alternates), and an old-style worktree made by
overlay-worktree's wt (tests/legacy_wt.py) at the source's main, with some work
in progress. The import runs under /usr/bin/time -v; one JSON line reports
its phase timings, the elapsed time and the maximum RSS. Everything is
unmounted and removed afterwards.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def fork_binary(checkout):
    """The fork's binary at the commit CHECKOUT records (deploy/build-fuse-overlayfs.sh's
    PREFIX/fuse-overlayfs-<commit>), under $OVERLAYFS_PIPELINE_SCRATCH/fuse-build.

    The bare PREFIX/fuse-overlayfs symlink names whatever was built last and needs no
    fork options at all: it refused lockfile= (the mount of every worktree), while the
    binary of the recorded commit accepts it."""
    scratch = os.environ.get('OVERLAYFS_PIPELINE_SCRATCH') or os.path.join(checkout, '.scratch')
    recorded = subprocess.run(['git', '-C', checkout, 'ls-tree', 'HEAD', 'third_party/fuse-overlayfs'],
                              capture_output=True, text=True, check=True).stdout.split()[2]
    path = os.path.join(scratch, 'fuse-build', f'fuse-overlayfs-{recorded[:12]}')
    if not os.access(path, os.X_OK):
        raise SystemExit(f'{path} is missing: build it once with deploy/build-fuse-overlayfs.sh {scratch}/fuse-build')
    return path


ap = argparse.ArgumentParser()
ap.add_argument('source')
ap.add_argument('bs')
ap.add_argument('--fuse', default=None, help='the fuse-overlayfs binary (default: the fork commit this checkout records)')
args = ap.parse_args()
src, bs = os.path.abspath(args.source), os.path.abspath(args.bs)
here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
fuse = args.fuse or fork_binary(here)
root = tempfile.mkdtemp(prefix='wt-measure-', dir='/dev/shm')
env = dict(os.environ, GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@t',
           GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1')
env.pop('BUILD_SNAPSHOTTER_CONFIG', None)
daemon = None
t_all = time.monotonic()


def run(*cmd, **kw):
    p = subprocess.run(cmd, env=kw.pop('env', env), text=True, capture_output=True, **kw)
    if p.returncode:
        raise SystemExit(f'{cmd[:4]} failed ({p.returncode}): {p.stderr[-800:]}')
    return p.stdout


try:
    # The binary and its worktree.py and worktree_holders.py side by side, as a release.
    rel = f'{root}/release'
    os.makedirs(rel)
    shutil.copy2(bs, f'{rel}/build-snapshotter')
    shutil.copy2(f'{here}/worktree.py', f'{rel}/worktree.py')
    shutil.copy2(f'{here}/worktree_holders.py', f'{rel}/worktree_holders.py')
    bsr = f'{rel}/build-snapshotter'
    user = f'{root}/user'
    run('git', 'clone', '-q', '--shared', '--no-checkout', src, user)
    oid = run('git', '-C', user, 'rev-parse', 'origin/main').strip()
    cfgp = f'{root}/pipeline.json'
    os.makedirs(f'{root}/ctl')
    ctl = f'{root}/ctl/control.sock'
    # The daemon listens on the config's control socket (init -control; 6ee344a
    # gave daemon no -control flag: it exits 2 and nothing listens).
    run(bsr, 'init', '-config', cfgp, '-root', f'{root}/backend', '-socket', f'{root}/run/p.sock', '-state',
        f'{root}/state', '-view', f'{root}/view', '-projects', f'{root}/projects', '-project-path', root,
        '-worktree-layers', f'{root}/layers', '-control', ctl, '-min-free-bytes', str(1 << 30))
    daemon = subprocess.Popen(['systemd-run', '--user', '--scope', '--quiet', '--collect', '-p', 'Delegate=yes',
                               bsr, 'daemon', '-config', cfgp], env=env,
                              stderr=open(f'{root}/daemon.err', 'w'))
    for _ in range(100):
        if os.path.exists(ctl):
            break
        if daemon.poll() is not None:  # no socket ever comes: say why now
            raise SystemExit(f'the daemon {bsr} exited {daemon.returncode} before listening on {ctl}: '
                             f'{open(f"{root}/daemon.err").read()[-1500:]}')
        time.sleep(0.05)
    tiny = f'{root}/tiny'
    run('git', 'init', '-q', '-b', 'main', tiny)
    open(f'{tiny}/x', 'w').write('x\n')
    run('git', '-C', tiny, 'add', '-A')
    run('git', '-C', tiny, 'commit', '-qm', 'x')
    os.makedirs(f'{root}/wt')
    open(f'{root}/p.yml', 'w').write(f'version: 1\nproject: p\nworktree:\n  root: {root}/wt\n  name: w-{{name}}-src\n')
    run(bsr, 'up', '-f', f'{root}/p.yml', '--source', tiny, env=dict(env, BUILD_SNAPSHOTTER_CONTROL=ctl))
    daemon.terminate()
    daemon.wait()
    daemon = None
    # The canonical repository borrows the source's objects; its published
    # line is the source's main (an operator's step for this measurement).
    canon = f'{root}/projects/p.git'
    with open(f'{canon}/objects/info/alternates', 'w') as f:
        f.write(os.path.join(src, '.git', 'objects') + '\n')
    run('git', '-C', canon, 'update-ref', 'refs/heads/published', oid)
    # The old-style worktree with work in progress.
    wtcfg = f'{root}/wt-config.json'
    json.dump({'repo': user, 'worktree_root': f'{root}/wt', 'lower_root': f'{root}/oldbase',
               'upper_root': f'{root}/oldupper', 'fuse_overlayfs': fuse}, open(wtcfg, 'w'))
    t0 = time.monotonic()
    run(sys.executable, f'{here}/tests/legacy_wt.py', '-c', wtcfg, 'create', 'm1', '--base', oid, cwd=user)
    legacy_create_s = time.monotonic() - t0
    m1 = f'{root}/wt/w-m1-src'
    tracked = run('git', '-C', m1, 'ls-files').split('\n')
    cpp = [p for p in tracked if p.endswith('.cpp')][:20]
    for p in cpp:
        with open(f'{m1}/{p}', 'a') as f:
            f.write('// work in progress\n')
    run('git', '-C', m1, 'add', cpp[0])
    for p in [p for p in tracked if p.endswith('.h')][:5]:
        os.remove(f'{m1}/{p}')
    with open(f'{m1}/untracked.bin', 'wb') as f:
        f.write(os.urandom(50 << 20))
    ienv = dict(env, BUILD_SNAPSHOTTER_CONFIG=cfgp, BUILD_SNAPSHOTTER=bsr, OVERLAYFS_PIPELINE_PROJECT='p',
                OVERLAYFS_PIPELINE_FUSE=fuse, OVERLAYFS_PIPELINE_WT_UPPERS=f'{root}/uppers')
    files = sum(len(fs) for _, _, fs in os.walk(m1))
    p = subprocess.run(['/usr/bin/time', '-v', bsr, 'worktree', 'import', m1, '--wt-config', wtcfg], env=ienv,
                       cwd=user, text=True, capture_output=True)
    rec = next((json.loads(l) for l in p.stdout.splitlines() if '"worktree"' in l), {})
    rss = re.search(r'Maximum resident set size \(kbytes\): (\d+)', p.stderr)
    wall = re.search(r'Elapsed \(wall clock\) time \(h:mm:ss or m:ss\): (\S+)', p.stderr)
    print(json.dumps({'source': src, 'base': oid, 'files_in_view': files, 'legacy_create_s': round(legacy_create_s, 1),
                      'import_rc': p.returncode, 'verify': rec.get('verify'), 'error': rec.get('error'),
                      'import_wall': wall and wall.group(1), 'import_max_rss_kb': rss and int(rss.group(1)),
                      'timing': rec.get('timing'), 'upper_bytes': rec.get('upper_bytes'),
                      'layer_file_bytes': rec.get('layer_file_bytes'), 'pinned_mtime': rec.get('pinned_mtime'),
                      'restaged': rec.get('restaged')}), flush=True)
    if p.returncode:
        print(p.stderr[-1500:], file=sys.stderr)
finally:
    if daemon:
        daemon.terminate()
        daemon.wait()
    for line in open('/proc/self/mountinfo').read().splitlines():
        mp = line.split()[4]
        if mp.startswith(root + '/'):
            subprocess.run(['fusermount3', '-u', '-z', mp], capture_output=True)
    time.sleep(2)
    shutil.rmtree(root, ignore_errors=True)
    print(json.dumps({'total_s': round(time.monotonic() - t_all, 1)}))
