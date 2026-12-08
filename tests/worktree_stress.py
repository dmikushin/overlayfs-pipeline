#!/usr/bin/env python3
"""worktree_stress.py [--mounts N] [--threads T] [--files F] [--depth D] -- many worktree mounts at once.

Builds a source chain of D layers (a flat base of F files plus D-1 deltas)
with worktree.py's service side in a disposable directory under /dev/shm,
mounts N fuse-overlayfs worktrees over it the way `worktree create` does
(squash, `threads=T`; T=0 leaves fuse-overlayfs's default of one worker per
CPU), then measures the daemons' threads, descriptors and RSS, and a
build-like read workload: every mount walked and every file read, 16 mounts
at a time. One JSON line of results; everything is unmounted and removed.
"""
import argparse
import concurrent.futures
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scratch_paths  # noqa: E402  (host paths: $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch)
import worktree  # noqa: E402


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
ap.add_argument('--mounts', type=int, default=150)
ap.add_argument('--threads', type=int, default=4)
ap.add_argument('--files', type=int, default=5000)
ap.add_argument('--depth', type=int, default=32)
ap.add_argument('--fuse', default=fork_binary(HERE))
args = ap.parse_args()

root = tempfile.mkdtemp(prefix='wt-stress-', dir='/dev/shm')
env = dict(os.environ, GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@t',
           GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1')
mounted = []


def git(*a):
    return subprocess.run(['git', '-C', f'{root}/src', *a], env=env, check=True, capture_output=True, text=True).stdout


def daemon_stats():
    threads = fds = rss = 0
    for mp in mounted:
        pid = worktree.Client.daemon_of(mp)
        threads += len(os.listdir(f'/proc/{pid}/task'))
        fds += len(os.listdir(f'/proc/{pid}/fd'))
        for line in open(f'/proc/{pid}/status'):
            if line.startswith('VmRSS:'):
                rss += int(line.split()[1]) * 1024
    return threads, fds, rss


def read_all(mp):
    n = b = 0
    for dirpath, _, filenames in os.walk(mp):
        for fn in filenames:
            p = os.path.join(dirpath, fn)
            if os.path.islink(p):
                continue
            with open(p, 'rb') as f:
                b += len(f.read())
            n += 1
    return n, b


try:
    os.makedirs(f'{root}/src')
    git('init', '-q', '-b', 'main')
    for i in range(args.files):
        d = f'{root}/src/d{i % 50}/s{i % 7}'
        os.makedirs(d, exist_ok=True)
        with open(f'{d}/f{i}.cpp', 'w') as f:
            f.write(f'int f{i}() {{ return {i}; }}\n' * 40)
    git('add', '-A')
    git('commit', '-qm', 'base')
    for k in range(args.depth - 1):
        os.makedirs(f'{root}/src/d{k % 50}/s0', exist_ok=True)  # only F>50 made d1..; a small --files needs them
        with open(f'{root}/src/d{k % 50}/s0/change.txt', 'w') as f:
            f.write(f'{k}\n')
        git('add', '-A')
        git('commit', '-qm', f'c{k}')
    subprocess.run(['git', 'init', '-q', '--bare', f'{root}/canon.git'], check=True)
    git('push', '-q', f'{root}/canon.git', 'HEAD:refs/heads/published')
    commits = git('rev-list', '--reverse', 'HEAD').split()
    # worktree.py's service side makes WTP_LAYERS' parent only when that parent
    # is setgid (as init and provision.sh -L make it, 0750|S_ISGID): every
    # directory below stays in the clients' group. Here ROOT is the parent.
    os.chmod(root, 0o750 | stat.S_ISGID)
    chain_env = dict(WTP_PROJECT='stress', WTP_REPO=f'{root}/canon.git', WTP_REF='refs/heads/published',
                     WTP_LAYERS=f'{root}/layers', WTP_ROOT=root, WTP_NAME='w-{name}', WTP_QUOTA='0',
                     WTP_PEER_UID=str(os.getuid()), WTP_MIN_FREE='0')
    c = worktree.Chain(chain_env)
    for oid in commits:  # one delta per commit, as extend does
        cid, chain = c.ensure(oid)
    lowers = c.lowers(chain)
    t0 = time.monotonic()
    for i in range(args.mounts):
        u, mp = f'{root}/u{i}', f'{root}/m{i}'
        for d in (f'{u}/upper', f'{u}/work', mp):
            os.makedirs(d)
        worktree.run_fuse(args.fuse, lowers, f'{u}/upper', f'{u}/work', mp, f'{u}/fuse.log', squash=True,
                          threads=args.threads or None)
        mounted.append(mp)
    mount_s = time.monotonic() - t0
    threads, fds, rss = daemon_stats()
    t0 = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(16) as pool:
        res = list(pool.map(read_all, mounted))
    read_s = time.monotonic() - t0
    threads2, fds2, rss2 = daemon_stats()
    print(json.dumps({'mounts': args.mounts, 'threads_option': args.threads, 'depth': len(chain['layers']),
                      'files_per_mount': res[0][0], 'mount_s': round(mount_s, 1),
                      'daemon_threads': threads, 'daemon_fds': fds, 'daemon_rss_bytes': rss,
                      'read_all_s': round(read_s, 1), 'files_read': sum(n for n, _ in res),
                      'bytes_read': sum(b for _, b in res), 'daemon_rss_after_read_bytes': rss2,
                      'daemon_threads_after_read': threads2, 'daemon_fds_after_read': fds2}), flush=True)
finally:
    for mp in mounted:
        subprocess.run(['fusermount3', '-u', '-z', mp], capture_output=True)
    time.sleep(1)
    shutil.rmtree(root, ignore_errors=True)
