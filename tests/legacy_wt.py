#!/usr/bin/env python3
"""wt -- copy-on-write git worktrees for many parallel agents.

Each worktree is a fuse-overlayfs mount: the lower layer is one shared export
of a commit (built once per commit, reused by every worktree on that base),
the upper layer holds only what the worktree changes.  A full checkout of the
OpenHRS repository costs 95 MiB to 1.8 GiB; 83 of them exhausted a /dev/shm
user quota on 2026-12-03.  The mount lives in the user's own mount namespace,
so editors, file tools and git see an ordinary directory.

Commands:
  wt create NAME [--base REV]     new worktree at REV (default: config "ref")
  wt status [NAME]                health: mount, daemon, lower, tracked files

This file is overlay-worktree's wt as imported in a270518, reduced to what the
legacy fixture needs: tests/folder_adopt_acceptance.py builds an unregistered
worktree with `create` and reads it with `status`, and nothing in this tree runs
`remove`, `list`, `recover`, `gc`, `verify`, `remount` or `migrate`.  The
commands and helpers those reached went with the worktree mode this repository
retired in 4909902.  The on-disk layout is unchanged: the mount at
worktree_root/worktree_name, the upper and its meta.json under upper_root, the
shared lowers with their .complete markers under lower_root.

Configuration: JSON file named by -c/--config or $WT_CONFIG, else
~/.config/overlay-worktree/config.json.  Keys:
  repo            repository whose worktrees are managed (required)
  ref             default base ref (default "refs/heads/main")
  worktree_root   directory of the mounts (required)
  worktree_name   pattern, "{name}" substituted (default "w-{name}-src")
  lower_root      shared lower layers (required)
  upper_root      per-worktree upper layers (required)
  log_file        JSON-lines audit log (optional)
  fuse_overlayfs  the fuse-overlayfs binary (default: from PATH).  It must pass
                  the rename/unlink self-test: fuse-overlayfs 1.18 does not
                  (build-fuse-overlayfs.sh builds a fixed upstream commit).
"""
import argparse
import datetime
import errno
import fcntl
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile

NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$')
# `git worktree lock` makes `git worktree remove --force` (single force) and
# `git worktree prune` refuse the worktree.  Without it an agent's
# `git worktree remove --force` deletes every file of the merged view through
# the mount (whiteouts in the upper), deletes the registration, then fails on
# the busy mountpoint -- the 2026-12-03 22:38 w5-ut-3 / w5-ut-3b orphans.
LOCK_REASON = 'overlay worktree managed by wt: remove it with `wt remove <name>`'


class WtError(Exception):
    """A refusal or failure with a message that names the cause."""


class Config:
    def __init__(self, path):
        if not os.path.exists(path):
            raise WtError(f'config {path} does not exist')
        with open(path) as f:
            raw = json.load(f)
        known = {'repo', 'ref', 'worktree_root', 'worktree_name', 'lower_root',
                 'upper_root', 'log_file', 'fuse_overlayfs'}
        unknown = set(raw) - known
        if unknown:
            raise WtError(f'config {path}: unknown keys {sorted(unknown)}')
        for key in ('repo', 'worktree_root', 'lower_root', 'upper_root'):
            if not raw.get(key):
                raise WtError(f'config {path}: "{key}" is required')
        self.repo = os.path.abspath(raw['repo'])
        self.ref = raw.get('ref', 'refs/heads/main')
        self.worktree_root = os.path.abspath(raw['worktree_root'])
        self.worktree_name = raw.get('worktree_name', 'w-{name}-src')
        self.lower_root = os.path.abspath(raw['lower_root'])
        self.upper_root = os.path.abspath(raw['upper_root'])
        self.log_file = raw.get('log_file')
        self.fuse_overlayfs = raw.get('fuse_overlayfs', 'fuse-overlayfs')
        if '{name}' not in self.worktree_name or '/' in self.worktree_name:
            raise WtError('config: worktree_name must contain {name} and no "/"')
        # Lower and upper roots must not nest in each other or contain the
        # worktree root.  They may live inside the worktree root (OpenHRS keeps
        # all three under /dev/shm) as long as their names cannot be taken for
        # a worktree.
        for a, b in ((self.lower_root, self.upper_root), (self.upper_root, self.lower_root),
                     (self.worktree_root, self.lower_root), (self.worktree_root, self.upper_root)):
            if a == b or (a + '/').startswith(b + '/'):
                raise WtError(f'config: {a} must not lie inside {b}')
        pre, post = self.worktree_name.split('{name}')
        for r in (self.lower_root, self.upper_root):
            n = os.path.basename(r)
            if os.path.dirname(r) == self.worktree_root and n.startswith(pre) and n.endswith(post):
                raise WtError(f'config: {r} has a worktree name inside worktree_root')

    def wt_path(self, name):
        return os.path.join(self.worktree_root, self.worktree_name.format(name=name))

    def upper_dir(self, name):
        return os.path.join(self.upper_root, name)

    def lower_dir(self, oid):
        return os.path.join(self.lower_root, oid)


class Wt:
    def __init__(self, cfg):
        self.cfg = cfg

    # -- infrastructure -------------------------------------------------
    def log(self, op, **fields):
        if not self.cfg.log_file:
            return
        rec = {'ts': datetime.datetime.now().isoformat(timespec='seconds'),
               'pid': os.getpid(), 'op': op, **fields}
        os.makedirs(os.path.dirname(os.path.abspath(self.cfg.log_file)), exist_ok=True)
        with open(self.cfg.log_file, 'a') as f:
            f.write(json.dumps(rec, sort_keys=True) + '\n')

    def git(self, *args, cwd=None, check=True, input=None):
        cmd = ['git', '-C', cwd or self.cfg.repo, *args]
        p = subprocess.run(cmd, capture_output=True, text=True, input=input)
        if check and p.returncode:
            raise WtError(f'git {" ".join(args)} failed ({p.returncode}): {p.stderr.strip()}')
        return p.stdout

    def lock(self, what):
        os.makedirs(self.cfg.lower_root, exist_ok=True)
        fd = os.open(os.path.join(self.cfg.lower_root, f'.{what}.lock'),
                     os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o644)
        fcntl.flock(fd, fcntl.LOCK_EX)
        return fd

    @staticmethod
    def unlock(fd):
        fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)

    @staticmethod
    def mount_state(path):
        """'mounted', 'stale' (FUSE daemon gone), or 'absent'."""
        try:
            with open('/proc/self/mountinfo') as f:
                listed = any(line.split()[4] == path for line in f)
        except OSError:
            listed = False
        if not listed:
            return 'absent'
        try:
            # stat() of the root may be answered from the kernel's attribute
            # cache after the daemon died; statvfs() always reaches the daemon.
            os.statvfs(path)
        except OSError as e:
            if e.errno == errno.ENOTCONN:
                return 'stale'
            raise
        return 'mounted'

    def meta(self, name):
        p = os.path.join(self.cfg.upper_dir(name), 'meta.json')
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def names(self):
        if not os.path.isdir(self.cfg.upper_root):
            return []
        return sorted(n for n in os.listdir(self.cfg.upper_root)
                      if os.path.exists(os.path.join(self.cfg.upper_root, n, 'meta.json')))

    # -- lower layers ---------------------------------------------------
    def tree_paths(self, oid):
        """Tracked paths of OID; gitlinks become directories in the export."""
        out = self.git('ls-tree', '-r', '-z', '--full-tree', oid)
        files, links = set(), set()
        for rec in out.split('\0'):
            if not rec:
                continue
            info, path = rec.split('\t', 1)
            mode = info.split()[0]
            (links if mode == '160000' else files).add(path)
        return files, links

    @staticmethod
    def export_paths(root):
        files, dirs = set(), set()
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for d in dirnames:
                full = os.path.join(dirpath, d)
                p = d if rel == '.' else f'{rel}/{d}'
                if os.path.islink(full):
                    files.add(p)
                else:
                    dirs.add(p)
            for fn in filenames:
                files.add(fn if rel == '.' else f'{rel}/{fn}')
        return files, dirs

    def verify_lower(self, oid, path=None):
        """Raise unless the export at PATH has exactly OID's tracked paths."""
        path = path or self.cfg.lower_dir(oid)
        want, links = self.tree_paths(oid)
        have, dirs = self.export_paths(path)
        missing, extra = want - have, have - want
        missing_links = links - dirs
        if missing or extra or missing_links:
            raise WtError(
                f'lower {path} does not match tree {oid[:12]}: '
                f'{len(missing)} missing (e.g. {sorted(missing)[:3]}), '
                f'{len(extra)} extra (e.g. {sorted(extra)[:3]}), '
                f'{len(missing_links)} gitlink dirs missing')
        return len(want), len(links)

    def ensure_lower(self, oid):
        lower = self.cfg.lower_dir(oid)
        marker = lower + '.complete'
        fd = self.lock('lower')
        try:
            if os.path.exists(marker):
                return lower
            tmp = lower + '.tmp'
            if os.path.exists(tmp):
                shutil.rmtree(tmp)
            if os.path.exists(lower):
                # A previous build died after rename but before the marker.
                shutil.rmtree(lower)
            os.makedirs(tmp)
            arch = subprocess.Popen(['git', '-C', self.cfg.repo, 'archive', '--format=tar', oid],
                                    stdout=subprocess.PIPE)
            tar = subprocess.run(['tar', '-x', '-C', tmp], stdin=arch.stdout,
                                 capture_output=True, text=True)
            arch.stdout.close()
            if arch.wait() or tar.returncode:
                raise WtError(f'export of {oid[:12]} failed: git archive rc={arch.returncode} '
                              f'tar rc={tar.returncode} {tar.stderr.strip()}')
            nfiles, nlinks = self.verify_lower(oid, tmp)
            os.rename(tmp, lower)
            with open(marker, 'w') as f:
                json.dump({'oid': oid, 'files': nfiles, 'gitlinks': nlinks}, f)
            self.log('lower-built', oid=oid, files=nfiles, gitlinks=nlinks)
            return lower
        finally:
            self.unlock(fd)

    # -- commands -------------------------------------------------------
    def create(self, name, base_rev=None):
        if not NAME_RE.match(name):
            raise WtError(f'bad name {name!r}: use [A-Za-z0-9._-], at most 64 characters')
        wt, upper = self.cfg.wt_path(name), self.cfg.upper_dir(name)
        if os.path.lexists(wt) or os.path.exists(upper):
            raise WtError(f'{wt} or {upper} exists; remove it first: wt remove {name}')
        base = self.git('rev-parse', '--verify', f'{base_rev or self.cfg.ref}^{{commit}}').strip()
        lower = self.ensure_lower(base)
        # A shared lower that lost or gained paths would make the worktree show
        # them as deletions or untracked files (2026-12-03 21:39: 6445 tracked
        # files under examples/ and third_party/ appeared deleted in a probe);
        # refuse instead of handing out a corrupt view.
        self.verify_lower(base, lower)
        os.makedirs(os.path.join(upper, 'upper'))
        os.makedirs(os.path.join(upper, 'work'))
        registered = mounted = False
        try:
            # git refuses a non-empty target, so register the worktree on the
            # still-empty directory, keep its .git pointer in the upper layer,
            # then mount the overlay over it.  No checkout: the lower already
            # holds BASE's tree, only the index is built.
            self.git('worktree', 'add', '--no-checkout', '--detach', wt, base)
            registered = True
            os.rename(os.path.join(wt, '.git'), os.path.join(upper, 'upper', '.git'))
            self.mount(name, lower)
            mounted = True
            self.git('reset', '-q', cwd=wt)
            self.lock_worktree(wt)
            dirty = self.git('status', '--porcelain', '--untracked-files=no', cwd=wt)
            if dirty:
                raise WtError(f'fresh worktree is not clean: {dirty.splitlines()[:3]}')
            with open(os.path.join(upper, 'meta.json'), 'w') as f:
                json.dump({'name': name, 'base': base, 'lower': lower, 'worktree': wt,
                           'created': datetime.datetime.now().isoformat(timespec='seconds')}, f)
        except Exception:
            if mounted:
                subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
            if registered:
                self.git('worktree', 'unlock', wt, check=False)
                self.git('worktree', 'remove', '--force', wt, check=False)
                self.git('worktree', 'prune', check=False)
            shutil.rmtree(upper, ignore_errors=True)
            if os.path.isdir(wt) and not os.listdir(wt):
                os.rmdir(wt)
            raise
        self.log('create', name=name, base=base, worktree=wt)
        return wt, base

    def lock_worktree(self, wt):
        self.git('worktree', 'lock', '--reason', LOCK_REASON, wt)

    def registration(self, wt):
        """(admin dir, locked) of the git registration of WT, or (None, False)."""
        out = self.git('worktree', 'list', '--porcelain')
        for block in out.split('\n\n'):
            keys = [l.split(' ', 1)[0] for l in block.splitlines()]
            path = next((l.split(' ', 1)[1] for l in block.splitlines()
                         if l.startswith('worktree ')), None)
            if path == wt:
                common = self.git('rev-parse', '--path-format=absolute', '--git-common-dir').strip()
                admin = None
                for d in os.listdir(os.path.join(common, 'worktrees')):
                    gd = os.path.join(common, 'worktrees', d, 'gitdir')
                    if os.path.exists(gd) and open(gd).read().strip() == os.path.join(wt, '.git'):
                        admin = os.path.join(common, 'worktrees', d)
                return admin, 'locked' in keys
        return None, False

    def fuse_selftest(self):
        """Refuse a fuse-overlayfs that resurrects lower files.

        fuse-overlayfs 1.18: rename a new file over a name that also exists in a
        lower layer, then unlink it -- no whiteout is written, the lower file
        reappears, and the next O_CREAT|O_EXCL fails with EEXIST.  Editors and
        tools that save by write-then-rename followed by `git checkout -- f` or
        `git reset --hard` hit exactly that (2026-12-03 23:00, w-main-fix-src).
        The result is cached per binary (path, size, mtime)."""
        exe = shutil.which(self.cfg.fuse_overlayfs) or self.cfg.fuse_overlayfs
        try:
            st = os.stat(exe)
        except OSError:
            raise WtError(f'fuse-overlayfs binary {exe} not found')
        key = hashlib.sha1(f'{exe}:{st.st_size}:{st.st_mtime_ns}'.encode()).hexdigest()[:16]
        os.makedirs(self.cfg.upper_root, exist_ok=True)
        marker = os.path.join(self.cfg.upper_root, f'.fuse-selftest-{key}')
        if os.path.exists(marker):
            return exe
        root = tempfile.mkdtemp(prefix='.fuse-selftest.', dir=self.cfg.upper_root)
        try:
            for d in ('low/d', 'up', 'work', 'm'):
                os.makedirs(os.path.join(root, d))
            with open(os.path.join(root, 'low/d/f'), 'w') as f:
                f.write('lower\n')
            run_fuse(exe, f'{root}/low', f'{root}/up', f'{root}/work', f'{root}/m',
                     f'{root}/fuse.log')
            try:
                d = os.path.join(root, 'm/d')
                with open(os.path.join(d, 't'), 'w') as f:
                    f.write('new\n')
                os.rename(os.path.join(d, 't'), os.path.join(d, 'f'))
                os.unlink(os.path.join(d, 'f'))
                resurrected = os.path.lexists(os.path.join(d, 'f'))
            finally:
                subprocess.run(['fusermount3', '-u', '-z', f'{root}/m'], capture_output=True)
        finally:
            shutil.rmtree(root, ignore_errors=True)
        if resurrected:
            raise WtError(f'{exe} resurrects a lower file after rename-over + unlink '
                          '(fuse-overlayfs 1.18 defect: `git checkout -- f` then fails with '
                          'EEXIST); configure "fuse_overlayfs" to a fixed build '
                          '(build-fuse-overlayfs.sh)')
        open(marker, 'w').close()
        return exe

    def mount(self, name, lower):
        wt, upper = self.cfg.wt_path(name), self.cfg.upper_dir(name)
        run_fuse(self.fuse_selftest(), lower, f'{upper}/upper', f'{upper}/work', wt,
                 f'{upper}/fuse.log')

    def status(self, name):
        m = self.meta(name) or {}
        wt = self.cfg.wt_path(name)
        rec = {'name': name, 'base': m.get('base'), 'worktree': wt,
               'mount': self.mount_state(wt)}
        lower = m.get('lower')
        rec['lower'] = 'complete' if lower and os.path.exists(lower + '.complete') else 'missing'
        admin, locked = self.registration(wt)
        rec['registered'] = admin is not None
        rec['locked'] = locked
        if admin is None and rec['mount'] != 'absent':
            # The registration was deleted behind wt's back (git worktree
            # remove/prune); nothing can be recovered, only discarded.
            rec['upper_bytes'] = dir_bytes(os.path.join(self.cfg.upper_dir(name), 'upper'))
            rec['health'] = f'orphaned: git registration gone; run `wt remove --discard {name}`'
            return rec
        if rec['mount'] == 'mounted' and not os.path.lexists(os.path.join(wt, '.git')):
            # Registered, mounted, but the merged view lost its .git file: the
            # contents were deleted through the mount (an agent's `rm -rf` of
            # the worktree after git refused to remove the mountpoint, 22:47 to
            # 23:28 on 2026-12-03).  The upper then holds top-level whiteouts.
            top = os.path.join(self.cfg.upper_dir(name), 'upper')
            wh = sum(1 for e in os.scandir(top)
                     if e.name.startswith('.wh.') or
                     (e.is_char_device() if hasattr(e, 'is_char_device') else
                      stat.S_ISCHR(e.stat(follow_symlinks=False).st_mode))) if os.path.isdir(top) else 0
            rec['top_level_whiteouts'] = wh
            rec['upper_bytes'] = dir_bytes(top)
            rec['health'] = (f'broken: {wt}/.git is missing from the merged view ({wh} top-level '
                             f'whiteouts: contents deleted through the mount); '
                             f'run `wt remove --discard {name}`')
            return rec
        if rec['mount'] == 'mounted':
            try:
                st = self.git('status', '--porcelain', cwd=wt)
            except WtError as e:
                rec['mount'] = 'broken'
                rec['error'] = str(e)
                rec['health'] = 'needs-recover'
                return rec
            rec['changed'] = sum(1 for l in st.splitlines() if not l.startswith('??'))
            rec['untracked'] = sum(1 for l in st.splitlines() if l.startswith('??'))
            rec['deleted'] = len(self.git('ls-files', '--deleted', cwd=wt).splitlines())
            rec['head'] = self.git('rev-parse', '--short=12', 'HEAD', cwd=wt).strip()
        rec['upper_bytes'] = dir_bytes(os.path.join(self.cfg.upper_dir(name), 'upper'))
        healthy = rec['mount'] == 'mounted' and rec['lower'] == 'complete' and admin is not None
        rec['health'] = 'ok' if healthy else 'needs-recover'
        return rec

def run_fuse(exe, lower, upper, work, mountpoint, log_path):
    """Start a fuse-overlayfs daemon whose stdout/stderr go to LOG_PATH.

    Never pipes: the daemon outlives this call, and a pipe whose reader is gone
    makes its next diagnostic raise SIGPIPE and kill it -- the mount turns into
    a dead endpoint (measured 23:30 with fuse-overlayfs 1.18 started under
    capture_output)."""
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    with open(log_path, 'ab') as log:
        start = log.tell()
        p = subprocess.run([exe, '-o', f'lowerdir={lower},upperdir={upper},workdir={work}',
                            mountpoint], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
    if p.returncode:
        with open(log_path, 'rb') as log:
            log.seek(start)
            tail = log.read().decode(errors='replace').strip()
        raise WtError(f'{exe} on {mountpoint} failed ({p.returncode}): {tail}')


def dir_bytes(path):
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            try:
                total += os.lstat(os.path.join(dirpath, fn)).st_blocks * 512
            except OSError:
                pass
    return total


def main(argv=None):
    ap = argparse.ArgumentParser(prog='wt', description=__doc__.split('\n')[0])
    ap.add_argument('-c', '--config', default=os.environ.get(
        'WT_CONFIG', os.path.expanduser('~/.config/overlay-worktree/config.json')))
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('create'); p.add_argument('name'); p.add_argument('--base')
    p = sub.add_parser('status'); p.add_argument('name', nargs='?')
    args = ap.parse_args(argv)
    try:
        w = Wt(Config(args.config))
        if args.cmd == 'create':
            wt, base = w.create(args.name, args.base)
            print(f'worktree={wt} base={base}')
        elif args.cmd == 'status':
            names = [args.name] if getattr(args, 'name', None) else w.names()
            bad = 0
            for n in names:
                rec = w.status(n)
                bad += rec['health'] != 'ok'
                print(json.dumps(rec, sort_keys=True))
            return 1 if bad else 0
        return 0
    except WtError as e:
        print(f'wt: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
