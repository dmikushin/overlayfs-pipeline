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
  wt remove NAME [--discard]      unmount, unregister, delete the upper layer
  wt list                         every worktree with state and upper size
  wt status [NAME]                health: mount, daemon, lower, tracked files
  wt recover [NAME]               remount worktrees whose FUSE daemon died
  wt gc [--apply]                 delete lower layers no worktree uses
  wt verify [OID]                 compare lower layers with their commit trees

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
import concurrent.futures
import datetime
import errno
import fcntl
import hashlib
import json
import os
import re
import select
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

    def holders(self, wt):
        """Processes of THIS mount namespace whose cwd, root or fds lie inside WT.

        A process in another mount namespace holds a separate copy of the mount;
        the lazy detach in remove() does not affect it, so it is not a holder."""
        found = []
        prefix = wt + '/'
        own_ns = os.readlink('/proc/self/ns/mnt')
        for pid in filter(str.isdigit, os.listdir('/proc')):
            base = f'/proc/{pid}'
            try:
                if os.readlink(f'{base}/ns/mnt') != own_ns:
                    continue
                links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
                links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
                comm = open(f'{base}/comm').read().strip()
            except OSError:
                continue
            if any(l == wt or l.startswith(prefix) for l in links):
                found.append(f'{pid}:{comm}')
        return found

    def remove(self, name, discard=False):
        wt, upper = self.cfg.wt_path(name), self.cfg.upper_dir(name)
        meta = self.meta(name)
        if meta is None and not os.path.lexists(wt):
            raise WtError(f'no worktree {name}')
        state = self.mount_state(wt)
        if state == 'mounted' and not discard:
            dirty = self.git('status', '--porcelain', cwd=wt)
            if dirty:
                raise WtError(f'{wt} has uncommitted changes ({len(dirty.splitlines())} paths); '
                              'commit them or pass --discard')
            head = self.git('rev-parse', 'HEAD', cwd=wt).strip()
            reach = self.git('branch', '-a', '--contains', head, check=False)
            tags = self.git('tag', '--contains', head, check=False)
            if not reach.strip() and not tags.strip():
                raise WtError(f'{wt} HEAD {head[:12]} is on no branch or tag; push or branch it '
                              'first, or pass --discard')
        if state == 'mounted':
            held = self.holders(wt)
            if held:
                raise WtError(f'{wt} is in use by {", ".join(held)}; leave it first')
        # Unlock while the registration still resolves: once unmounted, the
        # path holds no .git file, `git worktree remove` cannot validate it, and
        # `git worktree prune` skips locked entries -- the registration would
        # survive the removal (measured 22:58).
        self.git('worktree', 'unlock', wt, check=False)
        if state in ('mounted', 'stale'):
            # Lazy detach: a copy of this mount inside another mount namespace
            # (an OverlayFS build layer created while it existed) is a peer of
            # this shared mount, and a busy peer makes a plain unmount fail
            # with EBUSY although no process of this namespace holds it.
            p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)
            if p.returncode:
                raise WtError(f'unmount of {wt} failed ({p.returncode}): {p.stderr.strip()}')
        self.git('worktree', 'remove', '--force', wt, check=False)
        self.git('worktree', 'prune')
        shutil.rmtree(upper, ignore_errors=True)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.log('remove', name=name, discard=discard, prior_state=state)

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

    def recover(self, name):
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.cfg.wt_path(name)
        state = self.mount_state(wt)
        admin, locked = self.registration(wt)
        if admin is None:
            raise WtError(f'{wt} has no git registration (git worktree remove/prune ran on it); '
                          f'nothing to recover: wt remove --discard {name}')
        if not locked:
            # Worktrees made before the lock existed (the 22:15 migration).
            self.lock_worktree(wt)
        if state == 'mounted':
            return 'already-mounted' + ('' if locked else ', locked')
        if not os.path.exists(m['lower'] + '.complete'):
            self.ensure_lower(m['base'])
        if state == 'stale':
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        os.makedirs(wt, exist_ok=True)
        if os.listdir(wt):
            raise WtError(f'{wt} is not empty and not mounted; inspect it before recovering')
        self.mount(name, m['lower'])
        self.log('recover', name=name, prior_state=state)
        return f'remounted (was {state})'

    def gc(self, apply):
        fd = self.lock('lower')
        try:
            used = {(self.meta(n) or {}).get('base') for n in self.names()}
            out = []
            if not os.path.isdir(self.cfg.lower_root):
                return out
            for entry in sorted(os.listdir(self.cfg.lower_root)):
                if entry.endswith('.complete') or entry.startswith('.'):
                    continue
                oid = entry.removesuffix('.tmp')
                if oid in used and not entry.endswith('.tmp'):
                    continue
                out.append(entry)
                if apply:
                    shutil.rmtree(os.path.join(self.cfg.lower_root, entry))
                    marker = os.path.join(self.cfg.lower_root, oid + '.complete')
                    if not entry.endswith('.tmp') and os.path.exists(marker):
                        os.remove(marker)
            if apply:
                self.log('gc', removed=out)
            return out
        finally:
            self.unlock(fd)


    @staticmethod
    def copies_elsewhere(wt):
        """Pids (one per foreign mount namespace) whose namespace mounts WT."""
        own = os.readlink('/proc/self/ns/mnt')
        seen, found = set(), []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                ns = os.readlink(f'/proc/{pid}/ns/mnt')
                if ns == own or ns in seen:
                    continue
                seen.add(ns)
                with open(f'/proc/{pid}/mountinfo') as f:
                    if any(l.split()[4] == wt for l in f):
                        found.append(int(pid))
            except OSError:
                continue
        return found

    @staticmethod
    def daemon_of(wt):
        """(pid, binary) of the fuse-overlayfs process serving WT, or (None, None)."""
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')
                exe = os.readlink(f'/proc/{pid}/exe')
            except OSError:
                continue
            if len(cmd) >= 2 and os.path.basename(cmd[0].decode()).startswith('fuse-overlayfs') \
                    and wt.encode() in cmd:
                return int(pid), exe
        return None, None

    def remount(self, name):
        """Serve a mounted worktree with the configured fuse-overlayfs: lazy
        detach, mount again over the same lower/upper/work, and prove that git
        sees exactly the same state before and after."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.cfg.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; use wt recover {name}')
        if self.registration(wt)[0] is None:
            raise WtError(f'{wt} has no git registration; wt remove --discard {name}')
        held = self.holders_any_ns(wt)
        if held:
            raise WtError(f'{wt} is in use by {", ".join(held)}; stop it first')
        exe = self.fuse_selftest()
        old_pid, old_exe = self.daemon_of(wt)
        if old_exe and os.path.realpath(old_exe) == os.path.realpath(exe):
            return f'already served by {exe}'
        # A fuse daemon unmounts its mountpoint BY PATH when it exits, so a new
        # mount made at the same path before the old daemon is gone is torn
        # down by it (measured 23:34).  Detach, then wait for the old daemon's
        # exit on its pidfd before mounting.  The detach propagates to peer
        # copies in other namespaces; only a busy copy keeps the daemon alive.
        before = self.snapshot(wt, self.git)
        pidfd = os.pidfd_open(old_pid) if old_pid else None
        p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)
        if p.returncode:
            raise WtError(f'unmount of {wt} failed: {p.stderr.strip()}')
        if pidfd is not None:
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            exited = poller.poll(30_000)
            os.close(pidfd)
            if not exited:
                raise WtError(f'old daemon {old_pid} of {wt} did not exit after the detach '
                              f'(copies still mounted in namespaces of pids '
                              f'{self.copies_elsewhere(wt)}); {wt} is left unmounted with its '
                              f'upper intact: run wt recover {name} once pid {old_pid} is gone')
        self.mount(name, m['lower'])
        after = self.snapshot(wt, self.git)
        bad = [k for k in before if before[k] != after[k]]
        if bad:
            raise WtError(f'{wt}: git state differs after remount: {bad} '
                          f'(upper untouched at {self.cfg.upper_dir(name)})')
        if not self.registration(wt)[1]:
            self.lock_worktree(wt)
        self.log('remount', name=name, old_daemon=old_exe, new_daemon=exe)
        return f'remounted with {exe} (was {old_exe})'

    # -- migration of full-checkout worktrees ---------------------------
    def name_of(self, path):
        """Worktree name for PATH under worktree_root, or None."""
        pre, post = self.cfg.worktree_name.split('{name}')
        base = os.path.basename(path)
        if os.path.dirname(path) != self.cfg.worktree_root:
            return None
        if not (base.startswith(pre) and base.endswith(post)):
            return None
        name = base[len(pre):len(base) - len(post)]
        return name if NAME_RE.match(name) else None

    def full_worktrees(self):
        """Registered worktrees under worktree_root that are plain directories."""
        out = self.git('worktree', 'list', '--porcelain')
        found = []
        for block in out.split('\n\n'):
            lines = dict(l.split(' ', 1) if ' ' in l else (l, '') for l in block.splitlines())
            path = lines.get('worktree')
            if not path or path == self.cfg.repo or 'bare' in lines:
                continue
            if os.path.dirname(path) != self.cfg.worktree_root:
                continue
            if not os.path.isdir(path) or self.mount_state(path) != 'absent':
                continue
            found.append(path)
        return sorted(found)

    @staticmethod
    def holders_any_ns(path):
        """Processes in ANY mount namespace whose cwd, root or fds lie under PATH."""
        found, prefix = [], path + '/'
        for pid in filter(str.isdigit, os.listdir('/proc')):
            base = f'/proc/{pid}'
            try:
                links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
                links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
                comm = open(f'{base}/comm').read().strip()
            except OSError:
                continue
            if any(l == path or l.startswith(prefix) for l in links):
                found.append(f'{pid}:{comm}')
        return found

    def blob_sizes(self, shas):
        missing = [s for s in shas if s not in self._sizes]
        if missing:
            out = self.git('cat-file', '--batch-check=%(objectname) %(objectsize)',
                           input='\n'.join(missing) + '\n')
            for line in out.splitlines():
                sha, size = line.split()[:2]
                self._sizes[sha] = int(size) if size.isdigit() else 0
        return sum(self._sizes.get(s, 0) for s in shas)

    def tree_bytes(self, oid):
        if oid not in self._tree_bytes:
            out = self.git('ls-tree', '-r', '-l', '-z', oid)
            total = 0
            for rec in out.split('\0'):
                if rec:
                    size = rec.split('\t', 1)[0].split()[3]
                    total += int(size) if size.isdigit() else 0
            self._tree_bytes[oid] = total
        return self._tree_bytes[oid]

    def upper_cost(self, head, base):
        """Bytes of HEAD's blobs that differ from BASE (uncommitted state excluded:
        it is the same for every base)."""
        key = (head, base)
        if key not in self._costs:
            out = self.git('diff-tree', '-r', '--no-renames', '-z', base, head)
            parts = out.split('\0')
            shas = []
            for i in range(0, len(parts) - 1, 2):
                meta = parts[i].split()
                if len(meta) >= 4 and meta[1] != '160000' and set(meta[3]) != {'0'}:
                    shas.append(meta[3])
            self._costs[key] = self.blob_sizes(shas)
        return self._costs[key]

    def plan(self, dirs, forced_base=None):
        """Choose a lower for every worktree so that the sum of new lower bytes
        and upper bytes is minimal (greedy facility location).  Candidates are
        each worktree's merge-base with the ref, the ref itself and every
        complete lower that is an ancestor of the ref."""
        self._sizes, self._tree_bytes, self._costs = {}, {}, {}
        tip = self.git('rev-parse', '--verify', f'{self.cfg.ref}^{{commit}}').strip()
        heads, cands = {}, {tip}
        for d in dirs:
            head = self.git('rev-parse', 'HEAD', cwd=d).strip()
            heads[d] = head
            mb = self.git('merge-base', head, tip, check=False).strip()
            if mb:
                cands.add(mb)
        if os.path.isdir(self.cfg.lower_root):
            for e in os.listdir(self.cfg.lower_root):
                if e.endswith('.complete'):
                    oid = e[:-len('.complete')]
                    if subprocess.run(['git', '-C', self.cfg.repo, 'merge-base', '--is-ancestor',
                                       oid, tip]).returncode == 0:
                        cands.add(oid)
        if forced_base:
            cands = {self.git('rev-parse', '--verify', f'{forced_base}^{{commit}}').strip()}

        def lower_cost(b):
            return 0 if os.path.exists(self.cfg.lower_dir(b) + '.complete') else self.tree_bytes(b)

        def assign(opened):
            total = sum(lower_cost(b) for b in opened)
            choice = {}
            for d, h in heads.items():
                b = min(opened, key=lambda b: (self.upper_cost(h, b), b))
                choice[d] = b
                total += self.upper_cost(h, b)
            return total, choice

        best = None
        for c in sorted(cands):
            t, ch = assign([c])
            if best is None or t < best[0]:
                best = (t, ch, [c])
        improved = True
        while improved and not forced_base:
            improved = False
            for c in sorted(cands - set(best[2])):
                t, ch = assign(best[2] + [c])
                if t < best[0]:
                    best, improved = (t, ch, best[2] + [c]), True
        total, choice, opened = best
        return {d: {'base': choice[d], 'head': heads[d],
                    'est_upper_bytes': self.upper_cost(heads[d], choice[d]),
                    'new_lower_bytes': lower_cost(choice[d])} for d in dirs}, total

    @staticmethod
    def snapshot(wt, git):
        """Everything migration must preserve, as comparable values."""
        def g(*a):
            return git(*a, cwd=wt, check=False)
        return {
            'head': g('rev-parse', 'HEAD').strip(),
            'symref': g('symbolic-ref', '-q', 'HEAD').strip(),
            'status': g('status', '--porcelain=v1', '-z', '--untracked-files=all',
                        '--ignored=matching'),
            'diff': g('diff', '--binary'),
            'diff_cached': g('diff', '--cached', '--binary'),
            'stash': g('stash', 'list', '--format=%H'),
            'reflog': g('log', '-g', '--format=%H %gs', 'HEAD'),
            # Which registration the worktree's .git points to, and the index
            # itself (stage entries plus the skip-worktree/assume flags).
            'git_dir': g('rev-parse', '--absolute-git-dir').strip(),
            'index': g('ls-files', '--stage', '-v', '-z'),
        }

    @staticmethod
    def manifest(root):
        """path -> (type, mode, size, link target); '.git' file included."""
        out = {}
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                p = n if rel == '.' else f'{rel}/{n}'
                st = os.lstat(full)
                if os.path.islink(full):
                    out[p] = ('l', 0, 0, os.readlink(full))
                elif os.path.isdir(full):
                    out[p] = ('d', st.st_mode & 0o7777, 0, '')
                else:
                    out[p] = ('f', st.st_mode & 0o7777, st.st_size, '')
        return out

    def stage_upper(self, wt, lower, upper):
        """Build UPPER so that LOWER+UPPER == WT: hard-link (same filesystem,
        no new blocks) every entry of WT that differs from LOWER, write a
        whiteout for every entry of LOWER that WT lacks."""
        stats = {'linked': 0, 'whiteouts': 0, 'dirs': 0, 'equal': 0}
        fault = os.environ.get('WT_TEST_FAULT', '')

        def put(src, dst):
            try:
                os.link(src, dst, follow_symlinks=False)
            except OSError as e:
                if e.errno != errno.EXDEV:
                    raise
                if os.path.islink(src):
                    os.symlink(os.readlink(src), dst)
                else:
                    shutil.copy2(src, dst)
            stats['linked'] += 1

        def same_file(a, b):
            sa, sb = os.lstat(a), os.lstat(b)
            if (sa.st_mode & 0o7777) != (sb.st_mode & 0o7777) or sa.st_size != sb.st_size:
                return False
            with open(a, 'rb') as fa, open(b, 'rb') as fb:
                while True:
                    x, y = fa.read(1 << 20), fb.read(1 << 20)
                    if x != y:
                        return False
                    if not x:
                        return True

        def copy_tree(src, dst):
            # A directory absent from (or not a directory in) the lower: link
            # its whole content.
            os.makedirs(dst)
            stats['dirs'] += 1
            for n in os.listdir(src):
                s, d = os.path.join(src, n), os.path.join(dst, n)
                if os.path.isdir(s) and not os.path.islink(s):
                    copy_tree(s, d)
                else:
                    put(s, d)
            shutil.copystat(src, dst, follow_symlinks=False)

        def walk(w, l, u):
            wn = set(os.listdir(w))
            ln = set(os.listdir(l)) if os.path.isdir(l) and not os.path.islink(l) else set()
            if any(n.startswith('.wh.') for n in wn):
                raise WtError(f'{w} holds a name starting with ".wh.", which overlay would '
                              'read as a whiteout; refusing')
            for n in sorted(ln - wn):
                if fault == 'skip-whiteout' and stats['whiteouts'] == 0:
                    stats['whiteouts'] += 1
                    continue
                os.makedirs(u, exist_ok=True)
                open(os.path.join(u, '.wh.' + n), 'w').close()
                stats['whiteouts'] += 1
            for n in sorted(wn):
                ws, ls, us = os.path.join(w, n), os.path.join(l, n), os.path.join(u, n)
                if fault == 'drop-untracked' and n == 'untracked_probe.txt':
                    continue
                w_dir = os.path.isdir(ws) and not os.path.islink(ws)
                l_dir = os.path.isdir(ls) and not os.path.islink(ls)
                if w_dir and l_dir:
                    walk(ws, ls, us)
                    continue
                os.makedirs(u, exist_ok=True)
                if w_dir:
                    copy_tree(ws, us)
                elif os.path.lexists(ls) and not l_dir:
                    if os.path.islink(ws) or os.path.islink(ls):
                        if os.path.islink(ws) and os.path.islink(ls) and \
                                os.readlink(ws) == os.readlink(ls):
                            stats['equal'] += 1
                            continue
                    elif same_file(ws, ls):
                        stats['equal'] += 1
                        continue
                    put(ws, us)
                else:
                    put(ws, us)
            if os.path.isdir(u):
                shutil.copystat(w, u, follow_symlinks=False)

        os.makedirs(upper)
        walk(wt, lower, upper)
        return stats

    def migrate(self, wt, base=None):
        """Convert the full-checkout worktree WT into an overlay worktree in
        place.  Nothing of WT is deleted before the overlay view has been
        verified equal to it; any failure restores WT unchanged."""
        t0 = datetime.datetime.now()
        wt = os.path.abspath(wt)
        rec = {'worktree': wt}
        name = self.name_of(wt)
        if not name:
            raise WtError(f'{wt} is not <worktree_root>/{self.cfg.worktree_name}')
        rec['name'] = name
        if self.mount_state(wt) != 'absent':
            raise WtError(f'{wt} is already a mount')
        if not os.path.isfile(os.path.join(wt, '.git')):
            raise WtError(f'{wt} has no .git file; not a linked worktree')
        held = self.holders_any_ns(wt)
        if held:
            raise WtError(f'{wt} is in use by {", ".join(held)}; stop it first')
        upper_dir = self.cfg.upper_dir(name)
        if os.path.exists(upper_dir):
            raise WtError(f'{upper_dir} exists; a previous migration or worktree owns it')
        if base is None:
            plan, _ = self.plan([wt])
            base = plan[wt]['base']
        base = self.git('rev-parse', '--verify', f'{base}^{{commit}}').strip()
        rec['base'] = base
        lower = self.ensure_lower(base)
        self.verify_lower(base, lower)
        before = self.snapshot(wt, self.git)
        before_manifest = self.manifest(wt)
        old = wt + '.migrate-old'
        tmp_mnt = self.cfg.upper_dir(name) + '.verify'
        mounted_tmp = mounted_final = renamed = locked_here = False
        try:
            rec.update(self.stage_upper(wt, lower, os.path.join(upper_dir, 'upper')))
            os.makedirs(os.path.join(upper_dir, 'work'))
            os.makedirs(tmp_mnt)
            run_fuse(self.fuse_selftest(), lower, f'{upper_dir}/upper', f'{upper_dir}/work',
                     tmp_mnt, f'{upper_dir}/fuse.log')
            mounted_tmp = True
            view = self.manifest(tmp_mnt)
            if view != before_manifest:
                diff = sorted(set(view.items()) ^ set(before_manifest.items()))[:3]
                raise WtError(f'overlay view differs from {wt}: {diff}')
            subprocess.run(['fusermount3', '-u', '-z', tmp_mnt], check=True)
            mounted_tmp = False
            os.rmdir(tmp_mnt)
            # Lock the registration first: between the rename and the mount the
            # path does not exist, and a concurrent `git worktree prune` (any
            # agent's gc) would otherwise drop it.
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
                locked_here = True
            # Swap: the full checkout steps aside, the overlay takes its path.
            os.rename(wt, old)
            renamed = True
            os.mkdir(wt)
            self.mount(name, lower)
            mounted_final = True
            after = self.snapshot(wt, self.git)
            bad = [k for k in before if before[k] != after[k]]
            if bad:
                raise WtError(f'git state changed by migration: {bad}')
            with open(os.path.join(upper_dir, 'meta.json'), 'w') as f:
                json.dump({'name': name, 'base': base, 'lower': lower, 'worktree': wt,
                           'created': t0.isoformat(timespec='seconds'), 'migrated': True}, f)
        except Exception as e:
            if mounted_final:
                subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
            if mounted_tmp:
                subprocess.run(['fusermount3', '-u', '-z', tmp_mnt], capture_output=True)
            if renamed:
                if os.path.isdir(wt) and not os.listdir(wt):
                    os.rmdir(wt)
                os.rename(old, wt)
            if locked_here:
                self.git('worktree', 'unlock', wt, check=False)
            if os.path.isdir(tmp_mnt) and not os.listdir(tmp_mnt):
                os.rmdir(tmp_mnt)
            shutil.rmtree(upper_dir, ignore_errors=True)
            self.log('migrate-rolled-back', name=name, error=str(e))
            raise WtError(f'migration of {wt} rolled back, worktree unchanged: {e}') from None
        shutil.rmtree(old)
        rec['upper_bytes'] = dir_bytes(os.path.join(upper_dir, 'upper'))
        rec['verify'] = 'ok'
        rec['seconds'] = round((datetime.datetime.now() - t0).total_seconds(), 1)
        self.log('migrate', **rec)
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
    p = sub.add_parser('remove'); p.add_argument('name'); p.add_argument('--discard', action='store_true')
    sub.add_parser('list')
    p = sub.add_parser('status'); p.add_argument('name', nargs='?')
    p = sub.add_parser('recover'); p.add_argument('name', nargs='?')
    p = sub.add_parser('gc'); p.add_argument('--apply', action='store_true')
    p = sub.add_parser('verify'); p.add_argument('oid', nargs='?')
    p = sub.add_parser('remount'); p.add_argument('name', nargs='?')
    p.add_argument('--all', action='store_true')
    p = sub.add_parser('migrate')
    p.add_argument('dir', nargs='?')
    p.add_argument('--all', action='store_true')
    p.add_argument('--base')
    p.add_argument('--dry-run', action='store_true')
    p.add_argument('--jobs', type=int, default=8,
                   help='worktrees migrated in parallel (each is I/O bound; default 8)')
    args = ap.parse_args(argv)
    try:
        w = Wt(Config(args.config))
        if args.cmd == 'create':
            wt, base = w.create(args.name, args.base)
            print(f'worktree={wt} base={base}')
        elif args.cmd == 'remove':
            w.remove(args.name, args.discard)
            print(f'removed {args.name}')
        elif args.cmd in ('list', 'status'):
            names = [args.name] if getattr(args, 'name', None) else w.names()
            bad = 0
            for n in names:
                rec = w.status(n)
                bad += rec['health'] != 'ok'
                print(json.dumps(rec, sort_keys=True))
            return 1 if bad and args.cmd == 'status' else 0
        elif args.cmd == 'recover':
            for n in ([args.name] if args.name else w.names()):
                print(f'{n}: {w.recover(n)}')
        elif args.cmd == 'gc':
            for entry in w.gc(args.apply):
                print(('removed ' if args.apply else 'would remove ') + entry)
        elif args.cmd == 'verify':
            oids = [args.oid] if args.oid else sorted(
                e[:-len('.complete')] for e in os.listdir(w.cfg.lower_root) if e.endswith('.complete'))
            for oid in oids:
                nfiles, nlinks = w.verify_lower(oid)
                print(f'{oid}: ok files={nfiles} gitlinks={nlinks}')
            bad = 0
            if not args.oid:
                # Every worktree must still be a git worktree in its merged view.
                for n in w.names():
                    rec = w.status(n)
                    if rec['health'] != 'ok':
                        bad += 1
                        print(f'{n}: {rec["health"]}')
            return 1 if bad else 0
        elif args.cmd == 'remount':
            if bool(args.all) == bool(args.name):
                raise WtError('remount takes either NAME or --all')
            failed = 0
            for n in (w.names() if args.all else [args.name]):
                try:
                    print(json.dumps({'name': n, 'result': w.remount(n)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'migrate':
            if bool(args.all) == bool(args.dir):
                raise WtError('migrate takes either DIR or --all')
            dirs = w.full_worktrees() if args.all else [os.path.abspath(args.dir)]
            plan, total = w.plan(dirs, args.base)
            print(json.dumps({'plan_total_bytes': total, 'worktrees': len(dirs)}))
            if args.dry_run:
                for d in dirs:
                    print(json.dumps({'worktree': d, **plan[d]}, sort_keys=True))
                return 0

            def one(d):
                try:
                    return w.migrate(d, plan[d]['base'])
                except WtError as e:
                    return {'worktree': d, 'base': plan[d]['base'], 'verify': 'failed',
                            'error': str(e)}
            failed = 0
            with concurrent.futures.ThreadPoolExecutor(max(1, args.jobs)) as pool:
                for rec in pool.map(one, dirs):
                    failed += rec['verify'] != 'ok'
                    print(json.dumps(rec, sort_keys=True), flush=True)
            return 1 if failed else 0
        return 0
    except WtError as e:
        print(f'wt: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
