#!/usr/bin/env python3
"""worktree.py -- worktree mode of overlayfs-pipeline (taken over from overlay-worktree's `wt`).

Each worktree is a fuse-overlayfs mount that the CLIENT makes as itself.  Its
lower is a chain of source layers the SERVICE owns: a flat base (export of a
commit of the project's canonical repository) plus delta layers (changed files,
`.wh.<name>` whiteouts, `.wh..wh..opq` for replaced directories), each verified
against `git ls-tree` before it is marked complete.  The upper layer is the
caller's own; the mount squashes every owner to the caller
(squash_to_uid/gid), because a service-owned 0644 lower refuses writes with
EACCES otherwise (measured 2026-12-04 22:22).

Two sides, one file (installed next to build-snapshotter):

  worktree.py service OP ...  run by `build-snapshotter wtchain` as the service,
                              settings in WTP_* (worktree.go)
  worktree.py client CMD ...  run by `build-snapshotter worktree` as the caller

Client commands (`build-snapshotter worktree ...`):
  create NAME [--base REV]     new worktree at REV (default: the published tip)
  remove NAME [--discard]      unmount, unregister, delete the upper layer
  ls                           every worktree of the caller with state and size
  status [NAME]                health: mount, lowers, registration, lock
  recover [NAME]               remount worktrees whose FUSE daemon died
  verify                       verify the service's layers and every worktree
  import PATH|--all [--dry-run] [--jobs N] [--wt-config CFG] [--base REV]
                               take over worktrees made by overlay-worktree's wt
                               at the same path, with their work in progress

Client options: --project P (or $OVERLAYFS_PIPELINE_PROJECT), --repo DIR (the
user's repository; default: the one around the current directory), --uppers
DIR (default <root>/.overlayfs-pipeline-wt-<uid>/<project>), --fuse BINARY
(default: fuse-overlayfs from PATH; it must pass the rename/unlink self-test).
"""
import argparse
import collections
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
import tarfile
import tempfile
import time

NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$')
# `git worktree lock` makes `git worktree remove --force` (single force) and
# `git worktree prune` refuse the worktree.  Without it an agent's
# `git worktree remove --force` deletes every file of the merged view through
# the mount (whiteouts in the upper), deletes the registration, then fails on
# the busy mountpoint -- the 2026-12-03 22:38 w5-ut-3 / w5-ut-3b orphans.
LOCK_REASON = 'overlay worktree managed by overlayfs-pipeline: remove it with `build-snapshotter worktree remove <name>`'
# Compaction (measured basis: ~/scratch/overlayfs-pipeline/deltaexp, no cost
# up to depth 32): a new flat base once a chain is this deep, or once its
# deltas exceed this fraction of the base.
MAX_DEPTH = 32
MAX_DELTA_FRACTION = 0.05
OPAQUE = '.wh..wh..opq'
# Every file and directory of a layer carries the committer time of the
# layer's own commit (as `git archive` does for an export): an import may then
# serve a file from the chain only if that time is not older than the file's
# mtime in the old view; otherwise the file stays in the upper with its mtime.
# Extended attributes that are a layer implementation's own bookkeeping.
XATTR_PRIVATE = ('user.fuseoverlayfs.', 'trusted.overlay.', 'user.overlay.', 'security.')
# FUSE worker threads per worktree mount (fuse-overlayfs defaults to one per
# CPU: 91 threads and 96 descriptors per mount on an 88-CPU host).
FUSE_THREADS = int(os.environ.get('OVERLAYFS_PIPELINE_FUSE_THREADS', '4'))


class WtError(Exception):
    """A refusal or failure with a message that names the cause."""


class Refusal(WtError):
    """Refused for now (exit 75): quota, a held worktree."""


def run_git(repo, *args, check=True, input=None, env=None):
    p = subprocess.run(['git', '-C', repo, *args], capture_output=True, text=True, input=input, env=env)
    if check and p.returncode:
        raise WtError(f'git -C {repo} {" ".join(args)} failed ({p.returncode}): {p.stderr.strip()}')
    return p.stdout


# Engine-owned git state of a worktree (red team #8): the registration's HEAD,
# its branch, refs/worktree/* and its HEAD reflog live in
# <repo>/.git/worktrees/<id>, which any agent can delete. The service keeps
# them, append-only, in its private repository (WTP_PRIVATE_REPO, never the
# canonical one): every changed state is a new commit
#   refs/overlayfs-pipeline/worktrees/<name>/states/<seq, 12 digits>
# whose parents are the recorded commits (so they stay reachable) and whose
# message is the state as JSON. A client can add states, never delete or move
# one; only the service's size cap drops the oldest (audited). A name
# component may never be one of ENGINE_LEAVES nor start with '.', so the refs
# of `a` and of `a/b` never overlap.
ENGINE_REFS = 'refs/overlayfs-pipeline/worktrees'
ENGINE_LEAVES = ('HEAD', 'branch', 'refs', 'states')
# Entries of the HEAD reflog kept per state (newest).
ENGINE_REFLOG_MAX = 200
# `worktree ls` health of a worktree whose registration `worktree restore` rebuilt.
RESTORED = 'restored-from-engine-refs'
# Directories next to an upper that carry a worktree's name plus a marker
# (reaper, import, rechain, lock files): a name containing one is reserved.
RESERVED_INFIXES = ('.reaping-', '.orphan-', '.unimported-')
RESERVED_SUFFIXES = ('.reaping.json', '.rechain', '.view', '.verify', '.frozen', '.final', '.lock', '.damaged')
OID_RE = re.compile(r'^(?:[0-9a-f]{40}|[0-9a-f]{64})$')


def engine_ref_base(name):
    """refs/overlayfs-pipeline/worktrees/<name>, or WtError when NAME could be
    confused with another worktree's refs or with the engine's own entries."""
    why = None
    if not isinstance(name, str) or not name:
        why = 'empty'
    elif any(not c or c.startswith('.') or c in ENGINE_LEAVES for c in name.split('/')):
        why = f'a component is empty, starts with "." or is one of {"/".join(ENGINE_LEAVES)}'
    elif any(m in name for m in RESERVED_INFIXES) or name.endswith(RESERVED_SUFFIXES):
        why = f'it carries a reserved marker ({", ".join(RESERVED_INFIXES + RESERVED_SUFFIXES)})'
    elif subprocess.run(['git', 'check-ref-format', f'{ENGINE_REFS}/{name}/HEAD'], capture_output=True).returncode:
        why = 'it is not a valid git ref name component (git check-ref-format)'
    if why:
        raise WtError(f'worktree name {name!r} refused for engine refs: {why}')
    return f'{ENGINE_REFS}/{name}'


def engine_states(gitdir, name, limit=0):
    """NAME's states in GITDIR, newest first: dicts with seq, ref, commit and
    the JSON of the commit message (refs, reflog, admin, uid, time). An entry
    whose message does not parse or carries no valid HEAD is skipped (the
    newest VALID state wins)."""
    base = engine_ref_base(name)
    out = subprocess.run(['git', '-c', f'safe.directory={gitdir}', '--git-dir', gitdir, 'for-each-ref', '--sort=-refname',
                          '--format=%(refname) %(objectname)', f'{base}/states/'], capture_output=True, text=True)
    if out.returncode:
        raise WtError(f'reading the engine states of {name} in {gitdir} failed: {out.stderr.strip()}')
    states = []
    for line in out.stdout.splitlines():
        ref, commit = line.split()
        seq = ref.rsplit('/', 1)[1]
        if ref != f'{base}/states/{seq}' or not seq.isdigit():
            continue
        msg = subprocess.run(['git', '-c', f'safe.directory={gitdir}', '--git-dir', gitdir, 'log', '-1', '--format=%B', commit],
                             capture_output=True, text=True).stdout
        try:
            st = json.loads(msg)
            refs = st['refs']
            ok = isinstance(refs, dict) and OID_RE.match(refs.get('HEAD', '')) and \
                all(engine_leaf_ok(k) and OID_RE.match(v) for k, v in refs.items())
        except (ValueError, KeyError, TypeError, AttributeError):
            ok = False
        if not ok:
            continue
        st.update(seq=int(seq), ref=ref, commit=commit)
        states.append(st)
        if limit and len(states) >= limit:
            break
    return states


def read_engine_refs(gitdir, name):
    """{leaf: oid} of NAME's newest valid state in GITDIR (leaf: HEAD,
    branch/refs/heads/..., refs/worktree/...); {} without one."""
    st = engine_states(gitdir, name, limit=1)
    return dict(st[0]['refs']) if st else {}


def engine_leaf_ok(leaf):
    return leaf == 'HEAD' or (leaf.startswith('branch/refs/heads/') and len(leaf) > 18) or \
        (leaf.startswith('refs/worktree/') and len(leaf) > 14)


def mount_lock_path(mountpoint):
    """The lockfile base PATH of a mount that is not a worktree's own
    (import views, frozen copies): beside the mountpoint, made by the client.
    A worktree's own mount uses the service-owned service_lock_base."""
    return os.path.join(os.path.dirname(mountpoint), f'.{os.path.basename(mountpoint)}.mountlock')


def service_lock_base(layers, uid, name):
    """The lockfile base PATH of worktree NAME of UID's own mount (fork
    option lockfile=: the daemon holds PATH.alive for its life and PATH.busy
    while any handle is open). In the service-owned <layers>/mountlocks,
    created by the service at registration (gpt GS-C): a client cannot
    delete or replace it there; the daemon (the client's uid, the service's
    group) opens it through group write."""
    return os.path.join(layers, 'mountlocks', f'{uid}.{name}.mountlock')


def open_lockfile(path, create=False, mode=0o644):
    """An fd of the regular file PATH, never blocking (O_NONBLOCK: a FIFO in
    its place returns at once) and never following a symlink; None when it
    does not exist; WtError when it is anything but a regular file."""
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
    if create:
        flags = os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC
    try:
        fd = os.open(path, flags, mode)
    except FileNotFoundError:
        return None
    except OSError as e:
        raise WtError(f'lockfile {path}: {e.strerror}')
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        os.close(fd)
        raise WtError(f'lockfile {path} is not a regular file')
    return fd


def mounted_anywhere(mountpoint):
    """Pids whose mount table (any namespace this process can read) lists
    MOUNTPOINT; 0 stands for this process's own table."""
    seen, found = set(), []
    for pid in ['self'] + list(filter(str.isdigit, os.listdir('/proc'))):
        try:
            with open(f'/proc/{pid}/mountinfo') as f:
                text = f.read()
        except OSError:
            continue
        key = hashlib.sha1(text.encode()).hexdigest()
        if key in seen:
            continue
        seen.add(key)
        if any(l.split()[4] == mountpoint for l in text.splitlines()):
            found.append(0 if pid == 'self' else int(pid))
    return found


def mount_lock_held(base, mountpoint):
    """Whether a FUSE daemon may still serve MOUNTPOINT: BASE.alive is held
    (the daemon holds it until it exits, a crash included; across uids and
    mount namespaces), or, when that lockfile is missing or not a regular
    file, whenever any mount table this process can read lists the
    mountpoint. Never blocks."""
    try:
        fd = open_lockfile(base + '.alive')
    except WtError:
        fd = None
    if fd is None:
        return bool(mounted_anywhere(mountpoint))
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        return False
    except BlockingIOError:
        return True
    finally:
        os.close(fd)


def drop_mount_locks(mountpoint):
    """Remove the client-made lockfiles beside MOUNTPOINT (mounts that are
    not a worktree's own) once their daemon is gone (never while .alive is
    held: a new daemon would lock a file nobody finds)."""
    base = mount_lock_path(mountpoint)
    if not any(os.path.lexists(base + ext) for ext in ('.alive', '.busy')):
        return True
    if mount_lock_held(base, mountpoint):
        return False
    for ext in ('.alive', '.busy'):
        try:
            os.remove(mount_lock_path(mountpoint) + ext)
        except FileNotFoundError:
            pass
    return True


def fuse_mounts_of(paths):
    """pids of fuse-overlayfs daemons whose command line names any of PATHS
    (or a path below one) and whose mountpoint is still in their own mount
    table: a lazily detached mount is gone from it at once."""
    found = []
    for pid in filter(str.isdigit, os.listdir('/proc')):
        try:
            cmd = [a.decode(errors='replace') for a in open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0') if a]
            if len(cmd) < 2 or not os.path.basename(cmd[0]).startswith('fuse-overlayfs'):
                continue
            words = re.split(r'[,:=]', ' '.join(cmd[1:])) + cmd[1:]
            if not any(w == p or w.startswith(p + '/') for w in words for p in paths):
                continue
            with open(f'/proc/{pid}/mountinfo') as f:
                if any(l.split()[4] == cmd[-1] for l in f):
                    found.append(int(pid))
        except (OSError, IndexError):
            continue
    return found


# The points where a store operation (layer build, dedup, gc) can be killed
# with WTP_TEST_KILL_AT=<point>[:<n>] (SIGKILL at the n-th pass, default 1).
# None of these operations is journaled: each is idempotent on rerun (R4 in
# REPORT.md), and the test review_store_kill_points kills at every point
# listed here and checks the rerun ends complete with nothing left over.
STORE_KILL_POINTS = ('store-op-mark', 'store-object', 'build-link', 'build-renamed', 'dedup-created', 'dedup-link',
                     'gc-record', 'gc-object')


def proc_start(pid):
    """Start time of process PID (clock ticks since boot), or None if gone."""
    try:
        with open(f'/proc/{pid}/stat') as f:
            return int(f.read().rsplit(')', 1)[1].split()[19])
    except (OSError, IndexError, ValueError):
        return None


def fsync_dir(path):
    d = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(d)
    finally:
        os.close(d)


def write_json(path, obj, kill_at=False):
    """Replace PATH atomically. KILL_AT (test hook): SIGKILL once the
    temporary is written."""
    tmp = f'{path}.tmp-{os.getpid()}'
    with open(tmp, 'w') as f:
        json.dump(obj, f, sort_keys=True)
        f.write('\n')
        f.flush()
        os.fsync(f.fileno())
    if kill_at:
        os.kill(os.getpid(), 9)
    os.rename(tmp, path)
    # The rename itself is durable only once the directory is synced.
    d = os.open(os.path.dirname(os.path.abspath(path)), os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(d)
    finally:
        os.close(d)


def tree_index(repo, oid, env=None):
    """(path -> (mode, oid) of every blob and gitlink of OID, set of its
    directories); gitlinks are empty directories in an export."""
    out = run_git(repo, 'ls-tree', '-r', '-z', '--full-tree', oid, env=env)
    entries, dirs = {}, set()
    for rec in out.split('\0'):
        if not rec:
            continue
        info, path = rec.split('\t', 1)
        mode, _, obj = info.split()
        entries[path] = (mode, obj)
        parts = path.split('/')
        for i in range(1, len(parts)):
            dirs.add('/'.join(parts[:i]))
    return entries, dirs


def hash_paths(paths, repo):
    """Blob ids of the given absolute file paths (read-only: no -w)."""
    if not paths:
        return []
    p = subprocess.run(['git', '-C', repo, 'hash-object', '--no-filters', '--stdin-paths'],
                       input='\n'.join(paths) + '\n', capture_output=True, text=True)
    if p.returncode:
        raise WtError(f'git hash-object failed: {p.stderr.strip()}')
    return p.stdout.split()


def hash_link(target, repo):
    p = subprocess.run(['git', '-C', repo, 'hash-object', '--stdin'], input=target.encode(), capture_output=True)
    if p.returncode:
        raise WtError(f'git hash-object of a link target failed: {p.stderr.decode().strip()}')
    return p.stdout.decode().strip()


# ===================================================================== layers
def lock_holders(path):
    """pids holding a flock on PATH (from /proc/locks), best effort."""
    try:
        ino = os.stat(path).st_ino
        out = []
        for line in open('/proc/locks'):
            f = line.split()
            if 'FLOCK' in f and f[-3].endswith(f':{ino}'):
                out.append(f[-4] if f[-4].isdigit() else f[4])
        return out
    except OSError:
        return []


def check_tree_path(p):
    """Refuse a tree path that could leave a layer or be read as overlay
    metadata: every component must be a plain name."""
    for c in p.split('/'):
        if c in ('', '.', '..') or c.lower() == '.git' or c.startswith('.wh.') or '\0' in c:
            raise WtError(f'tree path {p!r}: component {c!r} is not allowed in a layer')


def beneath(root_fd, rel):
    """A descriptor of directory REL below ROOT_FD, created (0755) where
    missing; every component opened with O_NOFOLLOW, so a symlink can never
    lead out of the layer (RESOLVE_BENEATH, component by component)."""
    fd = os.dup(root_fd)
    for c in [x for x in rel.split('/') if x]:
        try:
            os.mkdir(c, 0o755, dir_fd=fd)
        except FileExistsError:
            pass
        try:
            nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
        finally:
            os.close(fd)
        fd = nfd
    return fd


def strip_content(manifest):
    """A manifest without the content hashes (as manifest(content=False))."""
    return {p: v[:4] + ('',) + v[5:] for p, v in manifest.items()}


def link_tree(src, dst):
    """DST as a copy of SRC made of hard links (directories new, with SRC's
    modes; files and symlinks linked, so no data is copied)."""
    os.makedirs(dst)
    for dirpath, dirnames, filenames in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        out = dst if rel == '.' else os.path.join(dst, rel)
        for d in dirnames:
            full = os.path.join(dirpath, d)
            if os.path.islink(full):
                os.link(full, os.path.join(out, d), follow_symlinks=False)
            else:
                os.mkdir(os.path.join(out, d))
        for f in filenames:
            os.link(os.path.join(dirpath, f), os.path.join(out, f), follow_symlinks=False)
    for dirpath, dirnames, _ in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        os.chmod(dst if rel == '.' else os.path.join(dst, rel), os.lstat(dirpath).st_mode & 0o7777)


def merged_view(layers):
    """The overlay view of LAYERS (directories, TOP FIRST), as overlayfs reads
    them: `.wh.<n>` hides n in the layers below, a directory holding
    `.wh..wh..opq` hides everything below it, a non-directory hides any
    directory below.  Returns path -> (kind, full path of the visible entry),
    kind 'f' (regular file), 'l' (symlink) or 'd' (directory)."""
    out = {}

    def visit(rel, dirs):
        seen, hidden = {}, set()
        for d in dirs:
            try:
                names = os.listdir(d)
            except FileNotFoundError:
                continue
            for n in names:
                if n.startswith('.wh.') or n in hidden:
                    continue
                full = os.path.join(d, n)
                st = os.lstat(full)
                kind = 'd' if stat.S_ISDIR(st.st_mode) else 'l' if stat.S_ISLNK(st.st_mode) else 'f'
                opaque = kind == 'd' and os.path.lexists(os.path.join(full, OPAQUE))
                if n not in seen:
                    seen[n] = [kind, full, [full] if kind == 'd' else [], opaque]
                elif seen[n][0] == 'd' and not seen[n][3]:
                    if kind == 'd':
                        seen[n][2].append(full)
                        seen[n][3] = opaque
                    else:
                        seen[n][3] = True  # a non-directory below ends the merge
            hidden |= {n[4:] for n in names if n.startswith('.wh.') and n != OPAQUE}
            if OPAQUE in names:
                break
        for n, (kind, full, subdirs, _) in seen.items():
            p = n if not rel else f'{rel}/{n}'
            out[p] = (kind, full)
            if kind == 'd':
                visit(p, subdirs)

    visit('', list(layers))
    return out


class Chain:
    """Service side: the project's source chains, layers and registry.

    Layout under WTP_LAYERS:
      layers/<lname>/       one layer: base-<oid> or delta-<from>-<to>
      layers/<lname>.json   its completion record (written after verification)
      chains/<id>.json      {"oid", "layers": [bottom .. top]}: a complete chain
      registry.json         "<uid>/<name>" -> {uid, name, base, chain}
      .lock                 every change happens under it
    """

    def __init__(self, env=os.environ):
        self.project = env['WTP_PROJECT']
        self.repo = env['WTP_REPO']
        self.private = env.get('WTP_PRIVATE_REPO', '')
        self.shadow_max_bytes = int(env.get('WTP_SHADOW_MAX_BYTES') or 0) or (8 << 30)
        self.ref = env['WTP_REF']
        self.root = env['WTP_LAYERS']
        self.mount_root = env['WTP_ROOT']
        self.name_pattern = env['WTP_NAME']
        self.quota = int(env.get('WTP_QUOTA') or 0)
        self.uid = int(env['WTP_PEER_UID'])
        self.peer_pid = env.get('WTP_PEER_PID', '')
        self.fault = env.get('WTP_TEST_FAULT', '')
        at = env.get('WTP_TEST_KILL_AT', '')
        self._kill_at, self._kill_n, self._kill_seen = at.split(':')[0], int((at.split(':') + ['1'])[1]), 0
        self.min_free = int(env.get('WTP_MIN_FREE') or 0)
        self.lock_timeout = int(env.get('WTP_LOCK_TIMEOUT') or 600)
        self.idle_reap_hours = float(env.get('WTP_IDLE_REAP_HOURS') or 0)
        self.durable_refs = json.loads(env.get('WTP_DURABLE_REFS') or '[]')
        self.trash_hours = float(env.get('WTP_TRASH_HOURS') or 0) or 24.0
        self.trash_max_bytes = int(env.get('WTP_TRASH_MAX_BYTES') or 0) or (1 << 30)
        self.store_lost_at = env.get('WTP_STORE_LOST_AT', '')
        try:
            self.project_state = json.loads(env.get('WTP_PROJECT_STATE') or '{}')
        except ValueError:
            self.project_state = {}
        self._path_times = {}
        os.umask(0o022)
        # worktree_layers is setgid (init, provision.sh -L, the unit's
        # ExecStartPre), so this and every directory below it stay in the
        # clients' group. A parent without setgid (recreated by hand after a
        # reboot) would give the project's layers the service's primary
        # group, and clients' mounts would fail with EACCES: refuse.
        if not os.path.isdir(self.root):
            parent = os.path.dirname(self.root)
            if not os.stat(parent).st_mode & stat.S_ISGID:
                raise WtError(f'worktree_layers {parent} is not setgid (mode {oct(os.stat(parent).st_mode & 0o7777)}); '
                              'recreate it as provision.sh -L does (install -d -m 2750 -o SERVICE -g GROUP)')
            os.makedirs(self.root, mode=0o750)
        for d in (self.layer_dir(''), os.path.join(self.root, 'chains')):
            os.makedirs(d, mode=0o755, exist_ok=True)

    # -- infrastructure
    def kill_point(self, name):
        """Test hook: SIGKILL at the n-th pass of point NAME (STORE_KILL_POINTS)."""
        if name == self._kill_at:
            self._kill_seen += 1
            if self._kill_seen == self._kill_n:
                os.kill(os.getpid(), 9)

    def layer_dir(self, lname):
        return os.path.join(self.root, 'layers', lname) if lname else os.path.join(self.root, 'layers')

    def lock(self):
        """The chain lock, waited for at most lock_timeout_seconds (exit 75
        after that, naming the holders), so one stuck operation cannot stall
        the daemon's maintenance or a client forever."""
        path = os.path.join(self.root, '.lock')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + self.lock_timeout
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    raise Refusal(f'project {self.project}: the chain lock {path} is held by pids {lock_holders(path)} '
                                  f'for more than {self.lock_timeout} s; refused for now')
                time.sleep(0.1)

    def git(self, *args, **kw):
        return run_git(self.repo, *args, **kw)

    def published(self):
        p = subprocess.run(['git', '-C', self.repo, 'rev-parse', '--verify', '--quiet', self.ref + '^{commit}'],
                           capture_output=True, text=True)
        return p.stdout.strip() if p.returncode == 0 else ''

    def chains(self):
        """id -> chain record."""
        out = {}
        d = os.path.join(self.root, 'chains')
        for e in sorted(os.listdir(d)):
            if e.endswith('.json'):
                with open(os.path.join(d, e)) as f:
                    out[e[:-5]] = json.load(f)
        return out

    def registry(self):
        p = os.path.join(self.root, 'registry.json')
        if not os.path.exists(p):
            return {}
        with open(p) as f:
            return json.load(f)

    def layer_record(self, lname):
        p = self.layer_dir(lname) + '.json'
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def lowers(self, chain):
        """lowerdir entries, TOP FIRST."""
        return [self.layer_dir(l) for l in reversed(chain['layers'])]

    def layers_bytes(self):
        total = 0
        for e in os.listdir(self.layer_dir('')):
            if e.endswith('.json'):
                with open(os.path.join(self.layer_dir(''), e)) as f:
                    total += json.load(f).get('bytes', 0)
        return total

    def resolve(self, rev):
        p = subprocess.run(['git', '-C', self.repo, 'rev-parse', '--verify', '--quiet', rev + '^{commit}'],
                           capture_output=True, text=True)
        if p.returncode:
            raise WtError(f'{rev} is not a commit of the canonical repository {self.repo}')
        return p.stdout.strip()

    # -- building and verifying layers
    def build_layer(self, lname, src, dst):
        """The layer turning tree SRC (None: empty, a flat base) into tree DST,
        in a temporary directory; returns (dir, stats, paths written).

        Tree paths come from repositories clients send: every component is
        checked (no empty, ".", "..", ".git" or ".wh." name) and every write
        goes through directory descriptors opened with O_NOFOLLOW below the
        layer, so nothing can land outside it."""
        tmp = self.layer_dir(f'.{lname}.tmp')
        if os.path.exists(tmp):
            shutil.rmtree(tmp)
        os.makedirs(tmp, mode=0o755)
        a, adirs = tree_index(self.repo, src) if src else ({}, set())
        b, bdirs = tree_index(self.repo, dst)
        for p in list(b) + list(a):
            check_tree_path(p)
        stamp = int(self.git('show', '-s', '--format=%ct', dst).strip()) * 10**9
        ta = self.path_times(src) if src else {}
        tb = self.path_times(dst)
        root = os.open(tmp, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            return self.write_layer_tree(lname, tmp, root, a, adirs, b, bdirs, stamp, ta, tb)
        finally:
            os.close(root)

    def write_layer_tree(self, lname, tmp, root, a, adirs, b, bdirs, stamp, ta, tb):
        def kind(entries, dirs, p):
            if p in dirs:
                return 'd'
            if p in entries:
                return 'g' if entries[p][0] == '160000' else 'b'
            return None

        def touch(dirpath, name):
            d = beneath(root, dirpath)
            try:
                fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644, dir_fd=d)
                os.close(fd)
                os.utime(name, ns=(stamp, stamp), dir_fd=d, follow_symlinks=False)
            finally:
                os.close(d)
        written, whiteouts, opaque = [], 0, set()
        # Removed paths: one whiteout at the topmost removed one.
        for p in sorted(set(a) | adirs):
            if kind(b, bdirs, p) is not None:
                continue
            parent = p.rsplit('/', 1)[0] if '/' in p else ''
            if parent and kind(b, bdirs, parent) != 'd':
                continue  # an ancestor is removed or replaced by a non-directory
            if self.fault == 'skip-whiteout' and whiteouts == 0:
                whiteouts += 1
                continue
            touch(parent, '.wh.' + p.rsplit('/', 1)[-1])
            whiteouts += 1
        # A directory (or gitlink) replacing something that is not a plain
        # directory, or a gitlink replacing a directory: opaque, so nothing of
        # the old entry shows through.
        for p in sorted(bdirs | {q for q, (m, _) in b.items() if m == '160000'}):
            ka, kb = kind(a, adirs, p), kind(b, bdirs, p)
            if ka is None or ka == kb or (kb == 'd' and ka == 'g'):
                if kb == 'g' and ka is None:
                    os.close(beneath(root, p))
                continue
            touch(p, OPAQUE)
            opaque.add(p)

        def under_opaque(p):
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts)))
        # Changed and added entries; under an opaque directory every one is
        # new. An entry is its mode, blob and defined mtime (path_times): a
        # path whose blob is unchanged but whose last change differs (changed
        # and changed back between the two commits) is written too, so the
        # view of every commit shows exactly its own times.
        todo = [(p, m, o, tb.get(p, stamp)) for p, (m, o) in sorted(b.items())
                if m != '160000' and (a.get(p) != (m, o) or ta.get(p) != tb.get(p) or under_opaque(p))]
        # Regular files are hard links to the project's blob store
        # (objects/<mode>/<blob id>-<mtime>): a file whose content, mode and
        # mtime are already in any layer costs no space; only missing objects
        # are read from git. Symlinks are written per layer, as before.
        need = [(p, m, o, t) for p, m, o, t in todo if m == '120000' or not os.path.exists(self.object_path(m, o, t))]
        self.admit([(p, m, o) for p, m, o, _ in need])
        data_of = {}
        for (p, m, o, t), data in self.cat_blobs(need):
            if m == '120000':
                data_of[p] = data
            else:
                self.store_object(m, o, data, t)
        for p, m, o, t in todo:
            parent, name = (p.rsplit('/', 1) if '/' in p else ('', p))
            d = beneath(root, parent)
            try:
                if m == '120000':
                    os.symlink(data_of[p].decode(), name, dir_fd=d)
                    os.utime(name, ns=(t, t), dir_fd=d, follow_symlinks=False)
                else:
                    os.link(self.object_path(m, o, t), name, dst_dir_fd=d, follow_symlinks=False)
                    self.kill_point('build-link')
            finally:
                os.close(d)
            written.append(p)
        for dirpath, _, _ in os.walk(tmp):
            # Directories inherit setgid from worktree_layers (the group came
            # with it); a view shows 0755 as the tree's directories are.
            os.chmod(dirpath, 0o755)
            os.utime(dirpath, ns=(stamp, stamp), follow_symlinks=False)
        gitlinks = {p: o for p, (m, o) in b.items() if m == '160000'}
        return tmp, {'written': len(written), 'whiteouts': whiteouts, 'opaque': len(opaque),
                     'gitlinks': gitlinks}, written

    def object_path(self, mode, oid, mtime):
        """The store's object for blob OID with MODE and MTIME (ns). The mtime
        is part of the key: every layer linking an object shows the time the
        engine defines for that path at that layer's commit (path_times), so
        sharing an inode never makes a file look older than its last change."""
        return os.path.join(self.root, 'objects', '755' if mode == '100755' else '644', f'{oid}-{mtime}')

    def cat_blobs(self, items):
        """(item, content) for each item (path, mode, blob id, ...) in order,
        read with one git cat-file --batch."""
        if not items:
            return
        cat = subprocess.Popen(['git', '-C', self.repo, 'cat-file', '--batch'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        # Requests are written by a thread while answers are read here, so
        # neither pipe fills up.
        import threading
        feeder = threading.Thread(target=lambda: (cat.stdin.write(''.join(it[2] + '\n' for it in items).encode()),
                                                  cat.stdin.close()))
        feeder.start()
        try:
            for it in items:
                header = cat.stdout.readline().split()
                if len(header) != 3 or header[1] != b'blob':
                    raise WtError(f'git cat-file {it[2]} ({it[0]}) gave {header!r}')
                data = cat.stdout.read(int(header[2]))
                cat.stdout.read(1)
                yield it, data
        finally:
            feeder.join()
            if cat.wait():
                raise WtError(f'git cat-file --batch failed ({cat.returncode})')

    def store_object(self, mode, oid, data, mtime):
        """Add blob OID with MODE and MTIME to the store (no-op when present),
        always created fresh from the blob's content with the engine's
        metadata only (mode from git, MTIME, no xattrs): written to a
        temporary name in the store, then renamed; never changed after
        (every layer shares its inode)."""
        path = self.object_path(mode, oid, mtime)
        if os.path.exists(path):
            return path
        os.makedirs(os.path.dirname(path), mode=0o755, exist_ok=True)
        tmp = f'{path}.tmp-{os.getpid()}'
        with open(tmp, 'wb') as f:
            f.write(data)
            os.fchmod(f.fileno(), 0o755 if mode == '100755' else 0o644)
            f.flush()
            os.fsync(f.fileno())
        os.utime(tmp, ns=(mtime, mtime))
        self.kill_point('store-object')
        os.rename(tmp, path)
        fsync_dir(os.path.dirname(path))
        return path

    def path_times(self, commit):
        """path -> mtime (ns) the engine defines for each path at COMMIT: the
        committer time of the last commit on COMMIT's first-parent line that
        changed the path (merges compared with their first parent). Along a
        line it never decreases, and it increases when the content changes,
        also when a change is reverted (a time per blob would give a reverted
        file its old time back, older than outputs built from the change)."""
        if commit in self._path_times:
            return self._path_times[commit]
        out = subprocess.run(['git', '-C', self.repo, 'log', '--first-parent', '--reverse', '--diff-merges=first-parent',
                              '--root', '--raw', '-z', '--no-abbrev', '--no-renames', '--format=%x01%ct', commit],
                             capture_output=True, check=True).stdout
        times = {}
        for chunk in out.split(b'\x01')[1:]:
            tokens = chunk.split(b'\0')
            t = int(tokens[0]) * 10**9
            i = 1
            while i < len(tokens) - 1:
                tok = tokens[i].lstrip(b'\n')
                if tok.startswith(b':'):
                    times[tokens[i + 1].decode('utf-8', 'surrogateescape')] = t
                    i += 2
                else:
                    i += 1
        self._path_times[commit] = times
        return times

    def real_bytes(self):
        """Disk bytes of the layers and the blob store, each inode once."""
        seen, total = set(), 0
        for top in (self.layer_dir(''), os.path.join(self.root, 'objects')):
            for dirpath, dirnames, filenames in os.walk(top):
                for n in dirnames + filenames:
                    try:
                        st = os.lstat(os.path.join(dirpath, n))
                    except OSError:
                        continue
                    if (st.st_dev, st.st_ino) not in seen:
                        seen.add((st.st_dev, st.st_ino))
                        total += st.st_blocks * 512
        return total

    def admit(self, todo):
        """Free-space admission before a layer is written: its blobs plus a
        block per file must leave WTP_MIN_FREE bytes free (the config's
        min_free_bytes, as for builds); exit 75 otherwise."""
        need = len(todo) * 4096
        if todo:
            out = self.git('cat-file', '--batch-check=%(objectsize)', input=''.join(o + '\n' for _, _, o in todo))
            need += sum(int(x) for x in out.split() if x.isdigit())
        st = os.statvfs(self.root)
        free = st.f_bavail * st.f_frsize
        if free - need < self.min_free:
            raise Refusal(f'project {self.project}: a layer of {need} bytes would leave {free - need} bytes free on '
                          f'{self.root}, under min_free_bytes {self.min_free}; refused for now')

    def verify_view(self, layers, oid, content_paths=None, recorded=None):
        """Raise unless the overlay view of LAYERS (top first) equals OID's tree:
        path set, kinds, executable bits, gitlinks as empty directories, and the
        blob id of every path in CONTENT_PATHS (None: every file)."""
        want, wdirs = tree_index(self.repo, oid)
        view = merged_view(layers)
        problems = []
        gitlinks = {p for p, (m, _) in want.items() if m == '160000'}
        for p in sorted(set(view) | set(want) | wdirs):
            v = view.get(p)
            if p in wdirs or p in gitlinks:
                if v is None or v[0] != 'd':
                    problems.append(f'{p}: want a directory, view has {v and v[0]}')
                continue
            if p not in want:
                problems.append(f'{p}: extra {v[0]} in the view')
                continue
            m = want[p][0]
            if v is None:
                problems.append(f'{p}: missing from the view')
            elif (m == '120000') != (v[0] == 'l') or v[0] == 'd':
                problems.append(f'{p}: want mode {m}, view has {v[0]}')
            elif v[0] == 'f' and bool(os.lstat(v[1]).st_mode & 0o100) != (m == '100755'):
                problems.append(f'{p}: executable bit differs from {m}')
        for g in gitlinks:
            if any(q.startswith(g + '/') for q in view):
                problems.append(f'{g}: gitlink directory is not empty in the view')
        # The metadata the engine defines for a regular file (D3): exactly
        # the mode git names, no extended attributes, and an mtime not older
        # than the path's last change at OID (path_times).
        times = self.path_times(oid)
        for p, (m, _) in want.items():
            v = view.get(p)
            if m not in ('100644', '100755') or v is None or v[0] != 'f':
                continue
            st = os.lstat(v[1])
            if stat.S_IMODE(st.st_mode) != (0o755 if m == '100755' else 0o644):
                problems.append(f'{p}: mode {oct(stat.S_IMODE(st.st_mode))} differs from {m}')
            xattrs = os.listxattr(v[1], follow_symlinks=False)
            if xattrs:
                problems.append(f'{p}: extended attributes {sorted(xattrs)[:3]}')
            if p in times and st.st_mtime_ns < times[p]:
                problems.append(f'{p}: mtime {st.st_mtime_ns} is older than its last change {times[p]}')
        if not problems:
            paths = [p for p in (want if content_paths is None else content_paths)
                     if p in want and want[p][0] != '160000']
            files = [p for p in paths if want[p][0] != '120000']
            for p, h in zip(files, hash_paths([view[p][1] for p in files], self.repo)):
                if h != want[p][1]:
                    problems.append(f'{p}: content {h[:12]} differs from blob {want[p][1][:12]}')
            for p in paths:
                if want[p][0] == '120000' and hash_link(os.readlink(view[p][1]), self.repo) != want[p][1]:
                    problems.append(f'{p}: link target differs from blob {want[p][1][:12]}')
        if recorded is not None:
            want_links = {p: o for p, (m, o) in want.items() if m == '160000'}
            if recorded != want_links:
                problems.append(f'gitlink ids recorded in the layer {sorted(set(recorded.items()) ^ set(want_links.items()))[:3]} '
                                'differ from the tree')
        if problems:
            # The first 4, plus the first of every other kind (the word after
            # the path), so one kind of problem cannot hide the others.
            shown = problems[:4]
            kinds = {q.split(': ', 1)[-1].split(' ', 1)[0] for q in shown}
            for q in problems[4:]:
                k = q.split(': ', 1)[-1].split(' ', 1)[0]
                if k not in kinds:
                    kinds.add(k)
                    shown.append(q)
            raise WtError(f'layers do not equal tree {oid[:12]}: {len(problems)} differences, '
                          f'e.g. {shown}')
        return len(want)

    def add_layer(self, below, lname, src, dst):
        """Build, verify (as the top of BELOW + it) and complete one layer."""
        rec = self.layer_record(lname)
        if rec is not None:
            return rec
        self.op_started('build')
        try:
            tmp, stats, written = self.build_layer(lname, src, dst)
            files = self.verify_view([tmp] + [self.layer_dir(l) for l in reversed(below)], dst,
                                     None if src is None else written)
            final = self.layer_dir(lname)
            if os.path.exists(final):
                shutil.rmtree(final)  # a build that died between rename and record
            # Durable before the record says complete (a store on disk).
            for dirpath, _, _ in os.walk(tmp):
                fsync_dir(dirpath)
            os.rename(tmp, final)
            self.kill_point('build-renamed')
            rec = {'name': lname, 'from': src, 'to': dst, 'files': files, 'bytes': dir_bytes(final), **stats}
            write_json(final + '.json', rec)
            return rec
        finally:
            self.op_finished()

    def save_chain(self, oid, layers):
        cid = hashlib.sha1(json.dumps(layers).encode()).hexdigest()[:16]
        p = os.path.join(self.root, 'chains', cid + '.json')
        if not os.path.exists(p):
            write_json(p, {'id': cid, 'oid': oid, 'layers': layers,
                           'created': datetime.datetime.now().isoformat(timespec='microseconds')})
        return cid

    def chain_for(self, oid):
        """Newest chain of OID whose layers are all complete, as (id, record), or None."""
        best = None
        for cid, c in self.chains().items():
            if c['oid'] == oid and all(self.layer_record(l) for l in c['layers']):
                if best is None or c['created'] >= best[1]['created']:
                    best = (cid, c)
        return best

    def top_gitlinks(self, chain):
        """The gitlink ids recorded with the chain's top layer (its commit's)."""
        rec = self.layer_record(chain['layers'][-1]) or {}
        return rec.get('gitlinks', {})

    def needs_flat(self, layers):
        if len(layers) >= MAX_DEPTH:
            return True
        base = self.layer_record(layers[0])
        deltas = sum(self.layer_record(l)['bytes'] for l in layers[1:])
        return base['bytes'] > 0 and deltas > MAX_DELTA_FRACTION * base['bytes']

    def check_quota(self):
        if not self.quota:
            return
        used = self.real_bytes()
        if used > self.quota:
            raise Refusal(f'project {self.project}: worktree layers use {used} bytes, over its worktree.quota '
                          f'{self.quota}; gc releases layers no registered worktree uses')

    def ensure(self, oid):
        """A complete chain of OID: existing, the chain of its nearest
        first-parent ancestor plus one delta, or a new flat base."""
        found = self.chain_for(oid)
        if found:
            # Every hand-out re-checks the path set (not the content): a layer
            # that lost or gained paths would show them as deletions or
            # untracked files (wt, 2026-12-03 21:39: 6445 tracked files appeared
            # deleted); refuse instead of handing out a corrupt view.
            self.verify_view(self.lowers(found[1]), oid, content_paths=[], recorded=self.top_gitlinks(found[1]))
            self.check_quota()
            return found
        self.check_quota()
        chained = {c['oid'] for c in self.chains().values()}
        # Candidates: chained commits on OID's first-parent history
        # (ancestors: a forward delta) and, on the published line, chained
        # commits after it (descendants: a reverse delta). Descendants first:
        # their layers are stamped with newer commit times, which an import
        # may serve without making a file older than its view had it.
        cands = []
        line = self.git('rev-list', '--first-parent', '--max-count=4096', self.ref).split() if self.published() else []
        pos = {o: i for i, o in enumerate(line)}
        if oid in pos:
            cands += sorted((pos[oid] - pos[d], d) for d in chained if d in pos and pos[d] < pos[oid])
        cands += [(i, anc) for i, anc in
                  enumerate(self.git('rev-list', '--first-parent', '--max-count=256', oid).split()[1:], 1)
                  if anc in chained]
        for _, near in cands:
            got = self.chain_for(near)
            if got is None:
                continue
            if self.needs_flat(got[1]['layers']):
                break
            below = got[1]['layers']
            lname = f'delta-{near}-{oid}'
            self.add_layer(below, lname, near, oid)
            cid = self.save_chain(oid, below + [lname])
            return cid, self.chains()[cid]
        lname = f'base-{oid}'
        self.add_layer([], lname, None, oid)
        cid = self.save_chain(oid, [lname])
        return cid, self.chains()[cid]

    # -- operations
    def op_info(self, args):
        return [{'project': self.project, 'repo': self.repo, 'ref': self.ref, 'published': self.published(),
                 'root': self.mount_root, 'name': self.name_pattern, 'layers': self.root, 'min_free': self.min_free,
                 'idle_reap_hours': self.idle_reap_hours, 'durable_refs': self.durable_refs,
                 'trash_hours': self.trash_hours, 'trash_max_bytes': self.trash_max_bytes,
                 'store_lost_at': self.store_lost_at, 'project_state': self.project_state,
                 'private_repo': self.private, 'shadow_max_bytes': self.shadow_max_bytes}]

    def op_ensure(self, args):
        """A chain of BASE; with -name also registered for the caller under
        the same lock, so no gc between the two can remove it."""
        oid = self.resolve(args.base or self.ref)
        fd = self.lock()
        try:
            cid, c = self.ensure(oid)
            if args.name:
                self.register(args.name, oid, cid)
        finally:
            os.close(fd)
        return [{'chain': cid, 'oid': oid, 'layers': c['layers'], 'lowers': self.lowers(c)}]

    def op_rechain(self, args):
        """A chain of BASE on the published tip's newest base (S4): when the
        caller's worktree NAME is registered on a chain over an older base,
        a delta from the tip's chain to BASE is built (verified like any
        layer) and held for the caller as NAME.rechain until `switch` (or
        `unregister` of NAME.rechain). Returns the chain, or the current one
        when it already lies on the newest base."""
        if not (args.name and args.base):
            raise WtError('rechain requires -name and -base')
        oid = self.resolve(args.base)
        fd = self.lock()
        try:
            reg = self.registry()
            current = reg.get(f'{self.uid}/{args.name}')
            tip = self.published()
            tipchain = self.chain_for(tip) if tip else None
            chains = self.chains()
            if current is None or tipchain is None or current['chain'] not in chains:
                raise WtError(f'{args.name}: no registered chain or no published chain to rechain onto')
            newest = tipchain[1]['layers'][0]
            if chains[current['chain']]['layers'][0] == newest:
                c = chains[current['chain']]
                return [{'chain': current['chain'], 'changed': False, 'layers': c['layers'], 'lowers': self.lowers(c)}]
            if oid == tip:
                cid, c = tipchain
            else:
                below = tipchain[1]['layers']
                lname = f'delta-{tip}-{oid}'
                self.add_layer(below, lname, tip, oid)
                cid = self.save_chain(oid, below + [lname])
                c = self.chains()[cid]
            self.register(args.name + '.rechain', oid, cid)
            return [{'chain': cid, 'changed': True, 'old_chain': current['chain'], 'layers': c['layers'],
                     'lowers': self.lowers(c)}]
        finally:
            os.close(fd)

    def op_switch(self, args):
        """Move the caller's worktree NAME onto the chain held as NAME.rechain."""
        fd = self.lock()
        try:
            reg = self.registry()
            new = reg.pop(f'{self.uid}/{args.name}.rechain', None)
            if new is None or f'{self.uid}/{args.name}' not in reg:
                raise WtError(f'{args.name}: no rechain held')
            reg[f'{self.uid}/{args.name}'] = {**new, 'name': args.name}
            write_json(os.path.join(self.root, 'registry.json'), reg)
            return [reg[f'{self.uid}/{args.name}']]
        finally:
            os.close(fd)

    def op_register(self, args):
        if not (args.name and args.base and args.chain):
            raise WtError('register requires -name, -base and -chain')
        fd = self.lock()
        try:
            return [self.register(args.name, args.base, args.chain)]
        finally:
            os.close(fd)

    def register(self, name, base, chain):
        """Record the caller's worktree NAME on CHAIN (under the chain lock)."""
        c = self.chains().get(chain)
        if c is None or c['oid'] != base or not all(self.layer_record(l) for l in c['layers']):
            raise WtError(f'chain {chain} is not a complete chain of {base[:12]}')
        reg = self.registry()
        key = f'{self.uid}/{name}'
        if key in reg and reg[key]['chain'] != chain:
            raise WtError(f'worktree {name} of uid {self.uid} is registered on chain '
                          f'{reg[key]["chain"]}; unregister it first')
        reg[key] = {'uid': self.uid, 'name': name, 'base': base, 'chain': chain,
                    'registered': datetime.datetime.now().isoformat(timespec='seconds')}
        write_json(os.path.join(self.root, 'registry.json'), reg)
        # The worktree mount's lockfiles, service-owned (gpt GS-C): mode
        # 0660 in the clients' group (worktree_layers is setgid), in a
        # directory clients cannot write.
        base = service_lock_base(self.root, self.uid, name)
        os.makedirs(os.path.dirname(base), mode=0o755, exist_ok=True)
        for ext in ('.alive', '.busy'):
            fd = open_lockfile(base + ext, create=True, mode=0o660)
            os.fchmod(fd, 0o660)
            os.close(fd)
        return reg[key]

    def op_unregister(self, args):
        # Red team #10: a client-callable unregister of a mounted worktree
        # made its layers collectable under the mount. Checked before the
        # chain lock (the check never blocks, and nothing a client puts at
        # the lockfile's path can hold the lock): the FUSE daemon holds the
        # mount's PATH.alive until it exits; a missing or replaced lockfile
        # falls back to every readable mount table.
        wt = os.path.join(self.mount_root, self.name_pattern.format(name=args.name))
        base = service_lock_base(self.root, self.uid, args.name)
        if f'{self.uid}/{args.name}' in self.registry() and mount_lock_held(base, wt):
            raise Refusal(f'worktree {args.name} of uid {self.uid} is served by a live FUSE daemon (its lockfile '
                          f'{base}.alive is held, or it is missing and a mount table lists {wt}); unregister refused: '
                          f'`worktree remove {args.name}` unmounts it first')
        fd = self.lock()
        try:
            reg = self.registry()
            gone = reg.pop(f'{self.uid}/{args.name}', None)
            write_json(os.path.join(self.root, 'registry.json'), reg)
            if gone and not mount_lock_held(base, wt):
                for ext in ('.alive', '.busy'):
                    try:
                        os.remove(base + ext)
                    except FileNotFoundError:
                        pass
        finally:
            os.close(fd)
        return [{'unregistered': args.name, 'was': gone}]

    def private_lock(self, wait=30):
        """The private repository's own lock (never the chain lock: engine
        state syncs and its gc must not stall chain operations, nor wait for
        them). WAIT seconds, then refused (75)."""
        path = f'{self.private}.lock'
        os.makedirs(os.path.dirname(path), exist_ok=True)
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + wait
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    raise Refusal(f'project {self.project}: the engine state lock {path} is held by pids '
                                  f'{lock_holders(path)} for more than {wait} s; refused for now')
                time.sleep(0.05)

    def private_repo(self):
        """The service-private repository of engine states and shadows
        (WTP_PRIVATE_REPO; its root is projects.shadow_root): mode 0700, its
        objects borrowing the canonical ones (alternates), so agents'
        unpublished commits never enter the canonical repository, which every
        reader of the project can read. Created on first use; the caller
        holds private_lock."""
        path = self.private
        if not path:
            raise WtError('no WTP_PRIVATE_REPO: this service has no private repository for engine state')
        if not os.path.isdir(path):
            tmp = f'{path}.tmp-{os.getpid()}'
            shutil.rmtree(tmp, ignore_errors=True)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            run_git(os.path.dirname(path), 'init', '-q', '--bare', tmp)
            with open(os.path.join(tmp, 'objects', 'info', 'alternates'), 'w') as f:
                f.write(os.path.join(os.path.abspath(self.repo), 'objects') + '\n')
            os.chmod(tmp, 0o700)
            os.rename(tmp, path)
        st = os.lstat(path)
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise WtError(f'{path} must be a directory of uid {os.getuid()} with mode 0700; it is '
                          f'{oct(st.st_mode & 0o7777)} of uid {st.st_uid}: engine state is not kept there')
        return path

    def stamp_path(self, name):
        return os.path.join(self.private_repo(), 'overlayfs-pipeline', 'worktrees', f'{name}.json')

    def registered_here(self, name, what):
        """Refuse unless the caller (peer uid) has NAME registered and no
        other uid has: engine state is per name. Reads registry.json without
        the chain lock (it is replaced atomically)."""
        reg = self.registry()
        if f'{self.uid}/{name}' not in reg:
            raise WtError(f'{what}: uid {self.uid} has no registered worktree {name}')
        others = sorted(e['uid'] for e in reg.values() if e['name'] == name and e['uid'] != self.uid)
        if others:
            raise Refusal(f'{what}: the name {name} is registered by uid {others} too; engine state is per name')

    def read_bounded(self, stream, limit, what):
        """All of STREAM, refused (WtError) past LIMIT bytes."""
        chunks, total = [], 0
        while True:
            b = stream.read(1 << 20)
            if not b:
                return b''.join(chunks)
            total += len(b)
            if total > limit:
                raise WtError(f'{what}: more than {limit} bytes (shadow_max_bytes); refused')
            chunks.append(b)

    def op_gitstate(self, args):
        """Add a state of the caller's worktree NAME to its engine states.
        stdin: one JSON line {"refs": {leaf: oid}, "reflog": [oid...],
        "admin": ID} (at most 1 MiB), then a pack of the objects they need
        beyond the published line (at most shadow_max_bytes). The caller's
        registration of NAME is checked before the pack is read. A state
        equal to the newest one only refreshes the time it was last
        checked. Nothing is ever deleted or moved: a new state is a new ref
        (append-only), created with `update-ref` against the all-zero old
        value."""
        base = engine_ref_base(args.name or '')
        line = sys.stdin.buffer.readline(1 << 20)
        try:
            head = json.loads(line)
            refs, admin = head['refs'], head.get('admin') or ''
            reflog = [o for o in head.get('reflog') or [] if isinstance(o, str)][-ENGINE_REFLOG_MAX:]
        except (ValueError, KeyError, TypeError, AttributeError) as e:
            raise WtError(f'gitstate: the request header is not {{"refs": {{...}}, "reflog": [...], "admin": ID}}: {e}')
        if not isinstance(refs, dict):
            raise WtError('gitstate: refs must be a map')
        for leaf, oid in refs.items():
            if not engine_leaf_ok(leaf) or not isinstance(oid, str) or not OID_RE.match(oid) or \
                    subprocess.run(['git', 'check-ref-format', f'{base}/{leaf}'], capture_output=True).returncode:
                raise WtError(f'gitstate: refused entry {leaf!r} -> {oid!r}')
        if 'HEAD' not in refs or not NAME_RE.match(admin) or not all(OID_RE.match(o) for o in reflog):
            # An empty map (the old delete) is refused here too: engine
            # states are never deleted by a client.
            raise WtError('gitstate: a state needs HEAD, valid reflog ids and the admin directory id')
        self.registered_here(args.name, 'gitstate')
        pack = self.read_bounded(sys.stdin.buffer, self.shadow_max_bytes, 'gitstate: the pack')
        fd = self.private_lock()
        try:
            repo = self.private_repo()
            if pack:
                p = subprocess.run(['git', '-C', repo, 'unpack-objects', '-q', '--strict'], input=pack, capture_output=True)
                if p.returncode:
                    raise WtError(f'gitstate: unpack-objects into {repo} failed: {p.stderr.decode(errors="replace").strip()}')
            have = lambda o: subprocess.run(['git', '-C', repo, 'cat-file', '-e', f'{o}^{{commit}}'],
                                            capture_output=True).returncode == 0
            missing = sorted(o for o in set(refs.values()) if not have(o))
            if missing:
                raise WtError(f'gitstate: {repo} lacks commits {[o[:12] for o in missing]}; send them in the pack')
            reflog = [o for o in reflog if have(o)]
            newest = engine_states(repo, args.name, limit=1)
            now = datetime.datetime.now().astimezone().isoformat(timespec='seconds')
            added = None
            if not newest or newest[0]['refs'] != refs or newest[0].get('admin') != admin or \
                    set(newest[0].get('reflog') or []) != set(reflog):
                seq = (newest[0]['seq'] + 1) if newest else 1
                empty = run_git(repo, 'hash-object', '-t', 'tree', '-w', '--stdin', input='').strip()
                parents = []
                for o in list(dict.fromkeys(list(refs.values()) + reflog)):
                    parents += ['-p', o]
                msg = json.dumps({'name': args.name, 'uid': self.uid, 'pid': self.peer_pid, 'refs': refs, 'reflog': reflog,
                                  'admin': admin, 'time': now}, sort_keys=True)
                env = dict(os.environ, GIT_AUTHOR_NAME='overlayfs-pipeline', GIT_AUTHOR_EMAIL='overlayfs-pipeline@localhost',
                           GIT_COMMITTER_NAME='overlayfs-pipeline', GIT_COMMITTER_EMAIL='overlayfs-pipeline@localhost')
                commit = run_git(repo, 'commit-tree', empty, *parents, input=msg, env=env).strip()
                added = f'{base}/states/{seq:012d}'
                run_git(repo, 'update-ref', added, commit, '0' * len(commit))
            stamp = self.stamp_path(args.name)
            os.makedirs(os.path.dirname(stamp), exist_ok=True)
            write_json(stamp, {'name': args.name, 'uid': self.uid, 'checked': now, 'checked_ts': time.time()})
        finally:
            os.close(fd)
        return [{'gitstate': args.name, 'added': added, 'checked': now}]

    def engine_summary(self, name):
        """(repo, every valid state newest first, stamp) of NAME; the caller
        holds private_lock."""
        repo = self.private_repo()
        states = engine_states(repo, name)
        try:
            with open(self.stamp_path(name)) as f:
                stamp = json.load(f)
        except (FileNotFoundError, ValueError):
            stamp = {}
        return repo, states, stamp

    @staticmethod
    def entry_of(st):
        return {'seq': st['seq'], 'time': st.get('time'), 'pid': st.get('pid'), 'head': st['refs']['HEAD'],
                'branch': next((k[len('branch/'):] for k in st['refs'] if k.startswith('branch/')), None)}

    def op_gitinfo(self, args):
        """Whether the caller's worktree NAME has an engine state: its
        entries (newest first: seq, time, pid of the appending request,
        HEAD, branch) and when it was last checked (no objects)."""
        engine_ref_base(args.name or '')
        self.registered_here(args.name, 'gitinfo')
        fd = self.private_lock()
        try:
            _, states, stamp = self.engine_summary(args.name)
        finally:
            os.close(fd)
        return [{'name': args.name, 'state': states[0] if states else None, 'states': len(states),
                 'entries': [self.entry_of(st) for st in states], 'checked': stamp.get('checked')}]

    def op_gitread(self, args):
        """The caller's engine state of NAME for restore: one JSON line
        {"state", "history", "stamp"} on stdout, then a pack of the
        recorded commits beyond the published line. "state" is the newest
        valid entry, or with -at SEQ that entry (the owner's way back from a
        bogus append)."""
        engine_ref_base(args.name or '')
        self.registered_here(args.name, 'gitread')
        fd = self.private_lock()
        try:
            repo, states, stamp = self.engine_summary(args.name)
            if args.at:
                picked = [st for st in states if st['seq'] == int(args.at)]
                if not picked:
                    raise WtError(f'gitread: {args.name} has no engine entry {args.at} (entries: '
                                  f'{[st["seq"] for st in states]})')
                states = picked + [st for st in states if st is not picked[0]]
            pack = b''
            if states:
                tip = self.published()
                oids = set(states[0]['refs'].values()) | set(states[0].get('reflog') or [])
                revs = ''.join(f'{o}\n' for o in sorted(oids)) + (f'^{tip}\n' if tip else '')
                p = subprocess.run(['git', '-C', repo, 'pack-objects', '--revs', '--stdout', '-q'], input=revs.encode(),
                                   capture_output=True)
                if p.returncode:
                    raise WtError(f'gitread: pack-objects in {repo} failed: {p.stderr.decode(errors="replace").strip()}')
                pack = p.stdout
        finally:
            os.close(fd)
        hist = [self.entry_of(st) for st in states[:10]]
        sys.stdout.buffer.write(json.dumps({'state': states[0] if states else None, 'history': hist,
                                            'stamp': stamp}).encode() + b'\n' + pack)
        sys.stdout.buffer.flush()
        return []

    def op_shadowgc(self, args):
        """Maintenance of the private repository (the daemon, every round):
        while it is larger than shadow_max_bytes, the oldest engine states
        go first (one audit line each in <repo>/overlayfs-pipeline/audit.jsonl,
        the newest state of a name last); then gc packs and prunes what no
        state reaches."""
        if not self.private or not os.path.isdir(self.private):
            return []
        fd = self.private_lock()
        try:
            repo = self.private_repo()
            audit = os.path.join(repo, 'overlayfs-pipeline', 'audit.jsonl')
            os.makedirs(os.path.dirname(audit), exist_ok=True)
            dropped = []
            run_git(repo, 'gc', '-q', '--prune=now')
            size = dir_bytes(repo)
            while size > self.shadow_max_bytes:
                out = run_git(repo, 'for-each-ref', '--format=%(refname) %(objectname) %(committerdate:unix)',
                              f'{ENGINE_REFS}/')
                states = []
                for l in out.splitlines():
                    ref, commit, when = l.split()
                    name, seq = ref[len(ENGINE_REFS) + 1:].rsplit('/states/', 1)
                    states.append((ref, commit, int(when), name, int(seq)))
                if not states:
                    break
                newest = {}
                for st in states:
                    newest[st[3]] = max(newest.get(st[3], 0), st[4])
                # Oldest first; a name's newest state only after every older one.
                order = sorted(states, key=lambda st: (st[4] == newest[st[3]], st[2], st[4]))
                batch = order[:max(1, len(order) // 4)]
                for ref, commit, when, name, seq in batch:
                    run_git(repo, 'update-ref', '-d', ref, commit)
                    rec = {'ts': datetime.datetime.now().isoformat(timespec='seconds'), 'event': 'engine-state-dropped',
                           'name': name, 'ref': ref, 'commit': commit, 'size_bytes': size,
                           'shadow_max_bytes': self.shadow_max_bytes}
                    with open(audit, 'a') as f:
                        f.write(json.dumps(rec, sort_keys=True) + '\n')
                    print(f'worktree service: engine state {ref} dropped: {repo} holds {size} bytes, over '
                          f'shadow_max_bytes {self.shadow_max_bytes}', file=sys.stderr)
                    dropped.append(ref)
                run_git(repo, 'gc', '-q', '--prune=now')
                size = dir_bytes(repo)
        finally:
            os.close(fd)
        return [{'shadowgc': repo, 'bytes': size, 'dropped': dropped}]

    def op_list(self, args):
        chains = self.chains()
        return [{**e, 'depth': len(chains.get(e['chain'], {}).get('layers', []))} for e in self.registry().values()]

    def op_extend(self, args):
        """One delta layer per published commit since the newest chained one."""
        tip = self.published()
        if not tip:
            return []
        fd = self.lock()
        try:
            hang = os.environ.get('WTP_TEST_HANG')
            if hang:
                # Test hook: a descendant that never returns while the chain
                # lock is held, as a hung git call would.
                subprocess.run([sys.executable, '-c', 'import time; time.sleep(3600)', hang])
            if self.chain_for(tip):
                return [{'extended': 0, 'tip': tip}]
            history = self.git('rev-list', '--first-parent', '--max-count=256', tip).split()
            start = next((i for i, o in enumerate(history) if self.chain_for(o)), None)
            todo = [tip] if start is None else list(reversed(history[:start]))
            for oid in todo:
                cid, _ = self.ensure(oid)
            return [{'extended': len(todo), 'tip': tip, 'chain': cid}]
        finally:
            os.close(fd)

    def op_compact(self, args):
        """A new flat base for the published tip when its chain is too deep or
        its deltas too large; the old chain stays while worktrees use it."""
        tip = self.published()
        if not tip:
            return []
        fd = self.lock()
        try:
            got = self.chain_for(tip)
            if got is None or not self.needs_flat(got[1]['layers']):
                return [{'compacted': False, 'tip': tip}]
            lname = f'base-{tip}'
            self.add_layer([], lname, None, tip)
            cid = self.save_chain(tip, [lname])
            return [{'compacted': True, 'tip': tip, 'chain': cid, 'old_chain': got[0]}]
        finally:
            os.close(fd)

    def op_gc(self, args):
        """Remove chains no registered worktree uses (except the published
        tip's newest), then layers no remaining chain uses."""
        fd = self.lock()
        try:
            reg = self.registry()
            chains = self.chains()
            keep = {e['chain'] for e in reg.values()}
            tip = self.published()
            tipchain = self.chain_for(tip) if tip else None
            if tipchain:
                keep.add(tipchain[0])
            drop_chains = sorted(set(chains) - keep)
            used = {l for cid in keep if cid in chains for l in chains[cid]['layers']} | self.pinned()
            drop_layers = sorted(e for e in os.listdir(self.layer_dir(''))
                                 if not e.endswith('.json') and not e.startswith('.') and e not in used)
            # A layer build's temporary directory (.<lname>.tmp): builds run
            # under this lock, so any one seen here was left by a build that
            # was killed; its files' links would keep their objects forever.
            dead_tmp = sorted(e for e in os.listdir(self.layer_dir(''))
                              if e.startswith('.') and e.endswith('.tmp') and os.path.isdir(self.layer_dir(e)))
            if args.apply:
                self.op_started('gc')
                for e in dead_tmp:
                    shutil.rmtree(self.layer_dir(e))
                for cid in drop_chains:
                    os.remove(os.path.join(self.root, 'chains', cid + '.json'))
                for l in drop_layers:
                    rec = self.layer_dir(l) + '.json'
                    if os.path.exists(rec):
                        os.remove(rec)  # the record first: never a record without its layer
                    self.kill_point('gc-record')
                    shutil.rmtree(self.layer_dir(l))
            # Blob objects no layer links any more (only the store holds them);
            # a temporary a killed store_object left has one link too.
            drop_objects = 0
            if args.apply:
                self.sweep_relink()  # a killed dedup's staged link holds an object
            objects = os.path.join(self.root, 'objects')
            for dirpath, _, filenames in os.walk(objects):
                for n in filenames:
                    full = os.path.join(dirpath, n)
                    try:
                        st = os.lstat(full)
                    except OSError:
                        continue
                    if st.st_nlink == 1:  # a killed store_object's temporary too
                        drop_objects += 1
                        if args.apply:
                            os.remove(full)
                            self.kill_point('gc-object')
            verb = 'removed' if args.apply else 'would remove'
            return ([{'chain': c, 'action': verb} for c in drop_chains]
                    + [{'layer': l, 'action': verb} for l in drop_layers]
                    + [{'dead_build': e, 'action': verb} for e in dead_tmp]
                    + ([{'objects': drop_objects, 'action': verb}] if drop_objects else []))
        finally:
            self.op_finished()
            os.close(fd)

    def op_started(self, op):
        """Mark a store operation (build, dedup, gc) as running: a mark left
        behind means it was killed, and recover then verifies every chain."""
        write_json(os.path.join(self.root, '.store-op.json'), {'op': op, 'pid': os.getpid()},
                   kill_at=self._kill_at == 'store-op-mark')
        self._marked = True

    def op_finished(self):
        """Clear the mark this process set, on every exit but a kill (gpt P1:
        a build refused by admission left it, and recover then re-verified
        every chain after each refused extend)."""
        if not getattr(self, '_marked', False):
            return
        self._marked = False
        p = os.path.join(self.root, '.store-op.json')
        if os.path.exists(p):
            os.remove(p)

    def op_recover(self, args):
        """The automatic rerun of the store's operations (R4 without a
        journal). The daemon runs it first in every maintenance round and at
        its start; the gc -apply of the same round removes what a killed
        layer build, dedup or gc left (staged links, .tmp layer directories,
        layers without a completion record, objects only the store links),
        and a killed build is redone by extend. This pass adds what gc cannot
        tell: when an operation was killed (its mark, or the temporary of a
        mark being written, is left), every complete chain is verified, and
        the kill is logged. The verify reads pinned layers without the chain
        lock (as verify does). It runs before gc, whose own mark would replace
        the killed one."""
        fd = self.lock()
        try:
            mark = os.path.join(self.root, '.store-op.json')
            # A kill inside write_json of the mark itself leaves only its
            # temporary: an operation was starting, so it counts as killed.
            temps = [n for n in os.listdir(self.root) if n.startswith('.store-op.json.tmp-')]
            for n in temps:
                os.remove(os.path.join(self.root, n))
            if not os.path.exists(mark) and not temps:
                return [{'killed_op': None}]
            killed = json.load(open(mark)).get('op') if os.path.exists(mark) else 'starting'
            chains = {cid: c for cid, c in self.chains().items() if all(self.layer_record(l) for l in c['layers'])}
            pin_fd, pin_path = self.pin({l for c in chains.values() for l in c['layers']})
            if os.path.exists(mark):
                os.remove(mark)
        finally:
            os.close(fd)
        try:
            out = {'killed_op': killed, 'verified': len(self.verify_chains(chains))}
        finally:
            os.remove(pin_path)
            os.close(pin_fd)
        print(f'worktree service: recover: killed_op={killed} verified={out["verified"]}', file=sys.stderr)
        return [out]

    def relink_dir(self):
        """Where dedup stages its links: in the store's root, never inside a
        layer, so a name made before a crash is never visible in a view."""
        return os.path.join(self.root, '.relink')

    def sweep_relink(self):
        """Remove links a killed dedup left staged (the startup sweep of dedup
        and gc)."""
        d = self.relink_dir()
        gone = 0
        if os.path.isdir(d):
            for n in os.listdir(d):
                os.remove(os.path.join(d, n))
                gone += 1
        return gone

    def op_dedup(self, args):
        """Re-link existing layers onto the blob store (layers built before it
        hold their own copy of every file, with whatever metadata they got).
        Each regular file of a complete layer whose content hashes to the blob
        its layer's commit names (hashed before anything is changed; a file
        that does not is left alone and reported) becomes a hard link to the
        object (mode, blob, path_times at the layer's commit). A missing object
        is created fresh from git's blob, never by adopting the old inode, so
        no old mode, mtime or xattr reaches the store. The link is made under
        .relink/ in the store root and renamed over the file: a crash leaves
        at most a staged link outside every layer, swept by the next dedup or
        gc. Every chain is verified after. -apply performs it."""
        fd = self.lock()
        try:
            swept = self.sweep_relink() if args.apply else 0
            before = self.real_bytes()
            plan = []  # (file, mode, blob, mtime)
            for e in sorted(os.listdir(self.layer_dir(''))):
                if e.endswith('.json') or e.startswith('.'):
                    continue
                rec = self.layer_record(e)
                if rec is None:
                    continue
                entries, _ = tree_index(self.repo, rec['to'])
                times = self.path_times(rec['to'])
                stamp = int(self.git('show', '-s', '--format=%ct', rec['to']).strip()) * 10**9
                top = self.layer_dir(e)
                for dirpath, _, filenames in os.walk(top):
                    for n in filenames:
                        full = os.path.join(dirpath, n)
                        p = os.path.relpath(full, top)
                        st = os.lstat(full)
                        if not stat.S_ISREG(st.st_mode) or n.startswith('.wh.') or p not in entries:
                            continue
                        m, oid = entries[p]
                        if m not in ('100644', '100755'):
                            continue
                        t = times.get(p, stamp)
                        obj = self.object_path(m, oid, t)
                        if os.path.exists(obj) and os.path.samefile(obj, full):
                            continue
                        plan.append((full, m, oid, t))
            # Hashed first: nothing is relinked onto a blob its file does not hold.
            hashes = hash_paths([x[0] for x in plan], self.repo)
            mismatched = [x[0] for x, h in zip(plan, hashes) if h != x[2]]
            plan = [x for x, h in zip(plan, hashes) if h == x[2]]
            missing = list({(m, oid, t): (full, m, oid, t) for full, m, oid, t in plan
                            if not os.path.exists(self.object_path(m, oid, t))}.values())
            out = [{'relinked': len(plan), 'created': len(missing), 'mismatched': len(mismatched),
                    'mismatched_files': mismatched[:20], 'swept': swept, 'bytes_before': before}]
            if args.apply:
                self.op_started('dedup')
                for (_, m, oid, t), data in self.cat_blobs(missing):
                    self.store_object(m, oid, data, t)
                    self.kill_point('dedup-created')
                os.makedirs(self.relink_dir(), mode=0o700, exist_ok=True)
                staged = os.path.join(self.relink_dir(), f'link-{os.getpid()}')
                touched = set()
                for full, m, oid, t in plan:
                    os.link(self.object_path(m, oid, t), staged)
                    self.kill_point('dedup-link')
                    os.rename(staged, full)
                    touched.add(os.path.dirname(full))
                for d in sorted(touched):
                    fsync_dir(d)
                out[0]['bytes_after'] = self.real_bytes()
        finally:
            self.op_finished()
            os.close(fd)
        if args.apply:
            out += self.op_verify(args)
        return out

    def op_verify(self, args):
        """Verify every complete chain without holding the chain lock for the
        whole read (825 s on the live layers, over lock_timeout): under the
        lock the chains are read and their layers pinned (gc keeps pinned
        layers, so a gc meanwhile cannot remove what this reads), then the
        lock is released for the reading."""
        fd = self.lock()
        try:
            chains = {cid: c for cid, c in self.chains().items() if all(self.layer_record(l) for l in c['layers'])}
            pin_fd, pin_path = self.pin({l for c in chains.values() for l in c['layers']})
        finally:
            os.close(fd)
        hold = os.environ.get('WTP_TEST_VERIFY_HOLD')  # test hook: verify paused after pinning
        while hold and os.path.exists(hold):
            time.sleep(0.05)
        try:
            return self.verify_chains(chains)
        finally:
            os.remove(pin_path)
            os.close(pin_fd)

    def pin(self, layers):
        """Pin LAYERS against gc while this process lives: pins/<pid>-<ns>.json
        held with a shared flock (a pid alone is no identity: each request
        runs in its own PID namespace). Returns the open descriptor; closing
        it ends the pin. Made under the chain lock, as gc reads pins."""
        d = os.path.join(self.root, 'pins')
        os.makedirs(d, mode=0o755, exist_ok=True)
        path = os.path.join(d, f'{os.getpid()}-{time.time_ns()}.json')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o644)
        fcntl.flock(fd, fcntl.LOCK_SH)
        os.write(fd, json.dumps({'layers': sorted(layers)}).encode())
        return fd, path

    def pinned(self):
        """Layers live pins hold; a pin nobody holds (its process ended) is
        removed. Called under the chain lock."""
        d = os.path.join(self.root, 'pins')
        out = set()
        for n in os.listdir(d) if os.path.isdir(d) else []:
            path = os.path.join(d, n)
            try:
                fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
            except FileNotFoundError:
                continue
            try:
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    os.remove(path)  # nobody holds it
                except BlockingIOError:
                    out |= set(json.loads(os.read(fd, 1 << 26) or b'{}').get('layers', []))
            finally:
                os.close(fd)
        return out

    def verify_chains(self, chains=None):
        out = []
        for cid, c in (self.chains() if chains is None else chains).items():
            if not all(self.layer_record(l) for l in c['layers']):
                continue  # incomplete: never handed out (chain_for), rebuilt by ensure
            n = self.verify_view(self.lowers(c), c['oid'], recorded=self.top_gitlinks(c))
            out.append({'chain': cid, 'oid': c['oid'], 'depth': len(c['layers']), 'files': n, 'verify': 'ok'})
        return out


def service_main(argv):
    ap = argparse.ArgumentParser(prog='worktree.py service')
    ap.add_argument('op')
    ap.add_argument('--base')
    ap.add_argument('--name')
    ap.add_argument('--chain')
    ap.add_argument('--at')
    ap.add_argument('--apply', action='store_true')
    args = ap.parse_args(argv)
    try:
        c = Chain()
        for rec in getattr(c, 'op_' + args.op)(args):
            print(json.dumps(rec, sort_keys=True), flush=True)
        return 0
    except Refusal as e:
        print(f'worktree service: {e}', file=sys.stderr)
        return 75
    except WtError as e:
        print(f'worktree service: {e}', file=sys.stderr)
        return 1


# ===================================================================== client
class Legacy:
    """The configuration of overlay-worktree's wt (the import source)."""

    def __init__(self, path):
        if not os.path.exists(path):
            raise WtError(f'wt config {path} does not exist')
        with open(path) as f:
            raw = json.load(f)
        for key in ('repo', 'worktree_root', 'lower_root', 'upper_root'):
            if not raw.get(key):
                raise WtError(f'wt config {path}: "{key}" is required')
        self.repo = os.path.abspath(raw['repo'])
        self.worktree_root = os.path.abspath(raw['worktree_root'])
        self.worktree_name = raw.get('worktree_name', 'w-{name}-src')
        self.lower_root = os.path.abspath(raw['lower_root'])
        self.upper_root = os.path.abspath(raw['upper_root'])
        self.fuse_overlayfs = raw.get('fuse_overlayfs', 'fuse-overlayfs')

    def name_of(self, path):
        pre, post = self.worktree_name.split('{name}')
        base = os.path.basename(path)
        if os.path.dirname(path) != self.worktree_root or not (base.startswith(pre) and base.endswith(post)):
            return None
        name = base[len(pre):len(base) - len(post)]
        return name if NAME_RE.match(name) else None

    def path(self, name):
        return os.path.join(self.worktree_root, self.worktree_name.format(name=name))

    def upper_dir(self, name):
        return os.path.join(self.upper_root, name)

    def meta(self, name):
        p = os.path.join(self.upper_dir(name), 'meta.json')
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def names(self):
        if not os.path.isdir(self.upper_root):
            return []
        return sorted(n for n in os.listdir(self.upper_root)
                      if os.path.exists(os.path.join(self.upper_root, n, 'meta.json')))


def holding_name_lock(wait):
    """Run a Client method that changes worktree NAME (its first argument)
    under the per-worktree lock, waiting WAIT seconds for it."""
    def wrap(fn):
        def locked(self, name, *args, **kwargs):
            self.name_lock(name, wait)
            try:
                return fn(self, name, *args, **kwargs)
            finally:
                self.name_unlock(name)
        locked.__name__, locked.__doc__ = fn.__name__, fn.__doc__
        return locked
    return wrap


class Client:
    def __init__(self, args):
        if os.geteuid() == 0 and not getattr(args, 'allow_root', False):
            # Uppers, locks and the registry entry belong to the calling uid:
            # run as the worktrees' owner (marcusmae), never through sudo.
            raise WtError('refusing to run as root: worktrees, their uppers and their registration belong to the '
                          'calling user; run as that user (or pass --allow-root if root really owns them)')
        self.project = args.project or os.environ.get('OVERLAYFS_PIPELINE_PROJECT')
        self.bs = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
        self.fault = os.environ.get('WT_TEST_FAULT', '')
        self._info = None
        self.standalone = getattr(args, 'published', None) is not None
        if not self.standalone:
            if not self.project:
                raise WtError('no project: pass --project P or set $OVERLAYFS_PIPELINE_PROJECT')
            common = run_git(args.repo or os.getcwd(), 'rev-parse', '--path-format=absolute',
                             '--git-common-dir').strip()
            self.repo = os.path.dirname(common) if os.path.basename(common) == '.git' else common
        self.fuse = args.fuse or os.environ.get('OVERLAYFS_PIPELINE_FUSE', 'fuse-overlayfs')
        self._uppers = args.uppers or os.environ.get('OVERLAYFS_PIPELINE_WT_UPPERS')
        self._uppers_default = False
        self._held = {}

    # -- infrastructure
    def svc(self, op, stdin=None, raw=False, **kw):
        """One service operation; STDIN (bytes) goes to its standard input.
        RAW: its standard output as bytes instead of JSON records."""
        cmd = [self.bs, 'wtchain', '-project', self.project, '-op', op]
        for k, v in kw.items():
            if v:
                cmd += [f'-{k}', v]
        p = subprocess.run(cmd, capture_output=True, input=stdin if stdin is not None else b'')
        out, err = p.stdout.decode(errors='replace'), p.stderr.decode(errors='replace')
        if p.returncode:
            raise (Refusal if p.returncode == 75 else WtError)(
                f'service {op} failed ({p.returncode}): {err.strip()}')
        if raw:
            return p.stdout
        return [json.loads(l) for l in out.splitlines() if l.startswith('{')]

    @property
    def info(self):
        if self._info is None:
            self._info = self.svc('info')[0]
        return self._info

    @property
    def uppers(self):
        if self._uppers is None:
            self._uppers_default = True
            self._uppers = os.path.join(self.info['root'], f'.overlayfs-pipeline-wt-{os.getuid()}', self.project)
        return self._uppers

    def ensure_uppers(self):
        """The caller's private area: created 0700 by the caller, or refused
        when it exists owned by someone else, as a symlink, or open to others
        (another user could read or rename the uppers in it)."""
        default_base = os.path.dirname(self.uppers) if self._uppers_default else None
        for d in [x for x in (default_base, self.uppers) if x]:
            os.makedirs(os.path.dirname(d), exist_ok=True)
            try:
                os.mkdir(d, 0o700)
            except FileExistsError:
                pass
            st = os.lstat(d)
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
                raise WtError(f'{d} must be a directory owned by uid {os.getuid()} with mode 0700; it is '
                              f'{"a symlink" if stat.S_ISLNK(st.st_mode) else "not a directory" if not stat.S_ISDIR(st.st_mode) else oct(st.st_mode & 0o7777)} '
                              f'owned by uid {st.st_uid}; refusing to keep worktree uppers there')
        return self.uppers

    def git(self, *args, cwd=None, check=True, input=None, env=None):
        return run_git(cwd or self.repo, *args, check=check, input=input, env=env)

    def canonical_env(self):
        """Read the canonical repository's objects without copying them into
        the user's repository (planning only)."""
        return dict(os.environ, GIT_ALTERNATE_OBJECT_DIRECTORIES=os.path.join(self.info['repo'], 'objects'))

    def wt_path(self, name):
        return os.path.join(self.info['root'], self.info['name'].format(name=name))

    def upper_dir(self, name):
        return os.path.join(self.uppers, name)

    def meta(self, name):
        p = os.path.join(self.upper_dir(name), 'meta.json')
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def names(self):
        """The caller's worktrees: directories whose meta.json names them
        (a frozen <name>.reaping-PID or a parked orphan carries the meta of
        its worktree, not its own name)."""
        if not os.path.isdir(self.uppers):
            return []
        out = []
        for n in os.listdir(self.uppers):
            meta = os.path.join(self.uppers, n, 'meta.json')
            try:
                with open(meta) as f:
                    if json.load(f).get('name') == n:
                        out.append(n)
            except (FileNotFoundError, NotADirectoryError):
                continue
            except (OSError, ValueError):
                # Unreadable or damaged: still the caller's worktree, so the
                # reaper reports it instead of skipping it silently. A frozen
                # or parked copy is told by its name.
                if NAME_RE.match(n) and '.reaping-' not in n and '.orphan-' not in n:
                    out.append(n)
        return sorted(out)

    def lost(self):
        """R7: worktrees a store loss took: git registrations that carry the
        engine's lock reason, whose path matches this project's worktrees and
        have no upper (nor meta). Each as (name, path, HEAD)."""
        out = []
        pre, post = self.info['name'].split('{name}', 1)
        root = self.info['root']
        listing = self.git('worktree', 'list', '--porcelain', check=False)
        for block in listing.split('\n\n'):
            lines = block.splitlines()
            path = next((l.split(' ', 1)[1] for l in lines if l.startswith('worktree ')), None)
            reason = next((l.split(' ', 1)[1] for l in lines if l.startswith('locked ')), '')
            head = next((l.split(' ', 1)[1] for l in lines if l.startswith('HEAD ')), '')
            if not path or reason != LOCK_REASON or os.path.dirname(path) != root:
                continue
            base = os.path.basename(path)
            if not (base.startswith(pre) and base.endswith(post) and len(base) > len(pre) + len(post)):
                continue
            name = base[len(pre):len(base) - len(post)]
            if os.path.exists(self.upper_dir(name)):
                continue
            out.append((name, path, head))
        return out

    def report_lost_once(self):
        """R7: each worktree a store loss took is reported once to the
        service's log, by the first client call after the loss (the daemon
        cannot read the users' repositories). Reported (name, HEAD) pairs are
        kept in <uppers>/.lost-reported.json."""
        lost = self.lost()
        if not lost:
            return
        path = os.path.join(self.uppers, '.lost-reported.json')
        try:
            done = json.load(open(path))
        except (OSError, ValueError):
            done = {}
        new = [(n, h) for n, _, h in lost if done.get(n) != h]
        for n, h in new:
            self.svc('event', name=n, event='worktree-lost', entry='', bytes='')
            self.audit('worktree-lost', name=n, head=h, store_lost_at=self.info.get('store_lost_at'))
            done[n] = h
        if new:
            self.ensure_uppers()
            write_json(path, done)

    def orphans(self):
        """Uppers parked by the reaper (<name>.orphan-<time>): work no worktree
        shows; copy what is needed out of them, then delete them."""
        if not os.path.isdir(self.uppers):
            return []
        return sorted(n for n in os.listdir(self.uppers) if '.orphan-' in n and os.path.isdir(os.path.join(self.uppers, n)))

    def fetch_published(self):
        """The published line's objects into the user's repository (FETCH_HEAD, as `land` does)."""
        # Not through FETCH_HEAD: concurrent creates in one repository
        # overwrite each other's (measured in review2_concurrency).
        tip = self.svc('info')[0]['published']
        self.git('-c', f'safe.directory={self.info["repo"]}', 'fetch', '-q', '--no-tags', '--no-write-fetch-head',
                 self.info['repo'], self.info['ref'])
        return self.git('rev-parse', '--verify', f'{tip}^{{commit}}').strip()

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

    def fuse_selftest(self):
        """Refuse a fuse-overlayfs that resurrects lower files.

        fuse-overlayfs 1.18 (and upstream 2.0.0 at the mount root): rename a
        new file over a name that also exists in a lower layer, then unlink it
        -- no whiteout is written, the lower file reappears, and the next
        O_CREAT|O_EXCL fails with EEXIST.  Editors and tools that save by
        write-then-rename followed by `git checkout -- f` or `git reset --hard`
        hit exactly that (2026-12-03 23:00, w-main-fix-src).  Checked in a
        subdirectory and at the root (tests/fuse_overlayfs_regress.py).  The
        result is cached per binary (path, size, mtime)."""
        exe = shutil.which(self.fuse) or self.fuse
        try:
            st = os.stat(exe)
        except OSError:
            raise WtError(f'fuse-overlayfs binary {exe} not found')
        key = hashlib.sha1(f'{exe}:{st.st_size}:{st.st_mtime_ns}'.encode()).hexdigest()[:16]
        self.ensure_uppers()
        marker = os.path.join(self.uppers, f'.fuse-selftest-{key}')
        if os.path.exists(marker):
            return exe
        root = tempfile.mkdtemp(prefix='.fuse-selftest.', dir=self.uppers)
        resurrected = []
        try:
            for d in ('low/d', 'up', 'work', 'm'):
                os.makedirs(os.path.join(root, d))
            for f in ('low/d/f', 'low/f', 'low/.git'):
                with open(os.path.join(root, f), 'w') as fh:
                    fh.write('lower\n')
            # With the worker option worktree mounts use: a binary without it
            # (upstream) fails here, before any worktree depends on it.
            os.makedirs(f'{root}/trash')
            run_fuse(exe, [f'{root}/low'], f'{root}/up', f'{root}/work', f'{root}/m', f'{root}/fuse.log',
                     threads=FUSE_THREADS, protect=['.git'], trash=f'{root}/trash')
            try:
                for d in (os.path.join(root, 'm/d'), os.path.join(root, 'm')):
                    with open(os.path.join(d, 't'), 'w') as f:
                        f.write('new\n')
                    os.rename(os.path.join(d, 't'), os.path.join(d, 'f'))
                    os.unlink(os.path.join(d, 'f'))
                    if os.path.lexists(os.path.join(d, 'f')):
                        resurrected.append(os.path.relpath(d, root))
                # The protection worktree mounts rely on (R2): a binary that
                # ignores protect= (an older build) must not pass.
                if not resurrected:
                    try:
                        os.unlink(os.path.join(root, 'm/.git'))
                        unprotected = True
                    except PermissionError:
                        unprotected = False
                    if unprotected:
                        raise WtError(f'{exe} does not protect .git (protect=.git ignored): use the fork built from '
                                      'third_party/fuse-overlayfs (deploy/build-fuse-overlayfs.sh)')
            finally:
                subprocess.run(['fusermount3', '-u', '-z', f'{root}/m'], capture_output=True)
        finally:
            shutil.rmtree(root, ignore_errors=True)
        if resurrected:
            raise WtError(f'{exe} resurrects a lower file after rename-over + unlink in {resurrected} '
                          '(`git checkout -- f` then fails with EEXIST); use the fixed build '
                          '(deploy/build-fuse-overlayfs.sh)')
        open(marker, 'w').close()
        return exe

    def mount(self, mountpoint, lowers, upper_dir):
        # protect=.git (R2): the worktree's root .git, its link to the
        # repository, cannot be removed, renamed, replaced, truncated or
        # changed through the mount (an rm -rf of the worktree whited it out).
        # trash (owner decision B): a file removed from the upper through the
        # mount is kept in <upper_dir>/trash (same filesystem: a hard link)
        # for worktree.trash_hours; `worktree undelete` restores it.
        os.makedirs(f'{upper_dir}/trash', mode=0o700, exist_ok=True)
        # The lockfiles exist before the daemon starts: a worktree's own mount
        # uses the service-owned ones its registration made; any other mount
        # (import views) gets client-made ones beside the mountpoint.
        lock = self.lock_base(mountpoint)
        if lock != mount_lock_path(mountpoint) and not os.path.exists(lock + '.alive'):
            # Registered before the service made lockfiles: client-made ones
            # beside the mountpoint (the service's check then falls back to
            # the mount tables) until the next registration makes them.
            lock = mount_lock_path(mountpoint)
        if lock == mount_lock_path(mountpoint):
            for ext, mode in (('.alive', 0o644), ('.busy', 0o600)):
                os.close(open_lockfile(lock + ext, create=True, mode=mode))
        run_fuse(self.fuse_selftest(), lowers, f'{upper_dir}/upper', f'{upper_dir}/work', mountpoint,
                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],
                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),
                 lockfile=lock)

    def lock_base(self, mountpoint):
        """service_lock_base for a worktree's own mountpoint, else
        mount_lock_path."""
        pre, post = self.info['name'].split('{name}', 1)
        base = os.path.basename(mountpoint)
        if os.path.dirname(mountpoint) == self.info['root'] and base.startswith(pre) and base.endswith(post) \
                and len(base) > len(pre) + len(post):
            return service_lock_base(self.info['layers'], os.getuid(), base[len(pre):len(base) - len(post)])
        return mount_lock_path(mountpoint)

    @staticmethod
    def holders(wt):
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

    @staticmethod
    def holders_any_ns(path, unreadable=None):
        """Processes in ANY mount namespace whose cwd, root or fds lie under
        PATH, as far as /proc shows them: a process of another uid (or a
        non-dumpable one) cannot be read and is skipped; with UNREADABLE (a
        list) their pids are appended to it. Best effort, never proof that
        nothing holds PATH."""
        found, prefix = [], path + '/'
        for pid in filter(str.isdigit, os.listdir('/proc')):
            base = f'/proc/{pid}'
            try:
                links = [os.readlink(f'{base}/cwd'), os.readlink(f'{base}/root')]
                links += [os.readlink(f'{base}/fd/{fd}') for fd in os.listdir(f'{base}/fd')]
                comm = open(f'{base}/comm').read().strip()
            except PermissionError:
                if unreadable is not None:
                    unreadable.append(int(pid))
                continue
            except OSError:
                continue
            if any(l == path or l.startswith(prefix) for l in links):
                found.append(f'{pid}:{comm}')
        return found

    @staticmethod
    def copies_elsewhere(wt):
        """Pids (one per foreign mount namespace) whose namespace mounts WT.
        A namespace of another uid (its ns link is unreadable) is identified
        by its mountinfo, which stays readable."""
        own = os.readlink('/proc/self/ns/mnt')
        seen, found = set(), []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                try:
                    ns = os.readlink(f'/proc/{pid}/ns/mnt')
                except PermissionError:
                    ns = None
                if ns == own or (ns is not None and ns in seen):
                    continue
                with open(f'/proc/{pid}/mountinfo') as f:
                    text = f.read()
                key = ns or hashlib.sha1(text.encode()).hexdigest()
                if key in seen:
                    continue
                seen.add(key)
                if any(l.split()[4] == wt for l in text.splitlines()):
                    owner = os.stat(f'/proc/{pid}').st_uid
                    found.append(int(pid) if owner == os.getuid() else f'{pid} (uid {owner})')
            except OSError:
                continue
        return found

    @staticmethod
    def daemon_of(wt):
        """pid of the fuse-overlayfs process serving WT, or None."""
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read().split(b'\0')
            except OSError:
                continue
            if len(cmd) >= 2 and os.path.basename(cmd[0].decode(errors='replace')).startswith('fuse-overlayfs') \
                    and wt.encode() in cmd:
                return int(pid)
        return None

    def detach_and_wait(self, wt, timeout=30, journaled=None):
        """Lazy detach, then wait on the daemon's pidfd: a fuse daemon unmounts
        its mountpoint BY PATH when it exits, so a new mount made at the same
        path before the old daemon is gone is torn down by it (measured
        2026-12-03 23:34).  The detach propagates to peer copies in other
        namespaces; only a busy copy keeps the daemon alive."""
        pid = self.daemon_of(wt)
        pidfd = os.pidfd_open(pid) if pid else None
        p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)
        if p.returncode:
            if pidfd is not None:
                os.close(pidfd)
            raise WtError(f'unmount of {wt} failed: {p.stderr.strip()}')
        if pidfd is not None:
            poller = select.poll()
            poller.register(pidfd, select.POLLIN)
            exited = poller.poll(int(timeout * 1000))
            os.close(pidfd)
            if not exited:
                # Say exactly what is mounted; nothing is put back here: a new
                # mount at this path would be torn down when this daemon exits.
                raise Refusal(f'the daemon {pid} of {wt} did not exit within {timeout} s after the detach: '
                              f'{wt} is {self.state_of(wt)} here, and the daemon still serves copies in the '
                              f'mount namespaces of pids {self.copies_elsewhere(wt)}')
        drop_mount_locks(wt)  # the client-made lockfiles of a view, if any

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

    def lock_worktree(self, wt):
        self.git('worktree', 'lock', '--reason', LOCK_REASON, wt)

    def engine_state(self, wt):
        """(refs, reflog) of the registration of WT as engine states keep it:
        refs {HEAD, branch/<ref HEAD points to>, refs/worktree/*} and the
        commits of its HEAD reflog (newest ENGINE_REFLOG_MAX), or None when
        there is no readable registration."""
        admin, _ = self.registration(wt)
        if admin is None:
            return None
        gd = ['--git-dir', admin]
        head = run_git(self.repo, *gd, 'rev-parse', '--verify', '-q', 'HEAD^{commit}', check=False).strip()
        if not head:
            return None
        state = {'HEAD': head}
        sym = run_git(self.repo, *gd, 'symbolic-ref', '-q', 'HEAD', check=False).strip()
        if sym.startswith('refs/heads/'):
            state[f'branch/{sym}'] = head
        for line in run_git(self.repo, *gd, 'for-each-ref', '--format=%(refname) %(objectname)', 'refs/worktree/').splitlines():
            ref, oid = line.split()
            state[ref] = oid
        return state, self.reflog_commits(os.path.join(admin, 'logs', 'HEAD'))

    def reflog_commits(self, log):
        """Commits a HEAD reflog file names (newest ENGINE_REFLOG_MAX) that
        this repository has."""
        out = []
        try:
            with open(log, errors='replace') as f:
                for line in f:
                    out += [o for o in line.split()[:2] if OID_RE.match(o) and o.strip('0')]
        except OSError:
            return []
        out = list(dict.fromkeys(reversed(out)))[:ENGINE_REFLOG_MAX]
        if not out:
            return []
        p = subprocess.run(['git', '-C', self.repo, 'cat-file', '--batch-check=%(objectname) %(objecttype)'],
                           input='\n'.join(out) + '\n', capture_output=True, text=True)
        return [l.split()[0] for l in p.stdout.splitlines() if l.endswith(' commit')]

    def sync_engine_refs(self, name, wt=None, strict=False):
        """Add the registration's git state to NAME's engine states in the
        service-private repository, through the service (wtchain -op
        gitstate; the caller cannot read that repository). The caller holds
        NAME's lock and the registration is still locked. Every call
        refreshes the time the service last checked the state ("as of" in
        restore); objects are sent only when the state changed since this
        client's record of its last accepted send (<uppers>/.<name>.gitstate.json);
        a send the service refuses for a missing object is repeated whole.
        No registration: nothing is sent. A name engine_ref_base refuses has
        no engine state: STRICT (create) raises, otherwise it is said on
        stderr."""
        try:
            engine_ref_base(name)
        except WtError as e:
            if strict:
                raise
            print(f'worktree: {e}; its git state has no engine copy', file=sys.stderr)
            return None
        sent = os.path.join(self.uppers, f'.{name}.gitstate.json')
        wt = wt or self.wt_path(name)
        got = self.engine_state(wt)
        if got is None:
            return None
        refs, reflog = got
        admin, _ = self.registration(wt)
        try:
            with open(sent) as f:
                before = json.load(f)
        except (OSError, ValueError):
            before = {}
        header = json.dumps({'refs': refs, 'reflog': reflog, 'admin': os.path.basename(admin)}).encode() + b'\n'
        published = self.info['published']
        oids = sorted(set(refs.values()) | set(reflog))
        prev = [o for o in set((before.get('refs') or {}).values()) | set(before.get('reflog') or [])
                if isinstance(o, str) and OID_RE.match(o)]
        if before.get('refs') == refs and set(before.get('reflog') or []) == set(reflog):
            attempts = [None, [published]]  # unchanged: no objects, unless the service lacks them
        else:
            attempts = [prev + [published], [published]]
        for i, excluded in enumerate(attempts):
            pack = b''
            if excluded is not None:
                revs = ''.join(f'{o}\n' for o in oids) + ''.join(f'^{o}\n' for o in sorted(set(excluded)) if o)
                p = subprocess.run(['git', '-C', self.repo, 'pack-objects', '--revs', '--stdout', '-q'], input=revs.encode(),
                                   capture_output=True)
                if p.returncode:
                    raise WtError(f'packing the git state of {name} failed: {p.stderr.decode(errors="replace").strip()}')
                pack = p.stdout
            try:
                self.svc('gitstate', name=name, stdin=header + pack)
                break
            except Refusal:
                raise
            except WtError as e:
                if i == len(attempts) - 1 or 'lacks commits' not in str(e):
                    if os.path.exists(sent):
                        os.remove(sent)  # pending: the next sync sends everything
                    raise
        write_json(sent, {'refs': refs, 'reflog': reflog})
        return refs

    def try_sync(self, name, wt=None):
        """sync_engine_refs that never fails the caller's operation: a
        failure is said on stderr and stays pending for the next sync."""
        try:
            return self.sync_engine_refs(name, wt)
        except WtError as e:
            print(f'worktree: engine state of {name} not recorded now ({e}); pending', file=sys.stderr)
            return None

    @holding_name_lock(10)
    def gitstate(self, name):
        """`worktree gitstate NAME`: the periodic engine state sync (its own
        timer, default every 5 min; never the mount watcher's)."""
        if self.meta(name) is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            return {'name': name, 'gitstate': None, 'skipped': 'not mounted'}
        refs = self.sync_engine_refs(name, wt)
        return {'name': name, 'gitstate': 'checked' if refs else None,
                'skipped': None if refs else 'no readable registration'}

    def engine_read(self, name, strict=False, at=None):
        """(state, history, stamp) of NAME from the service (gitread): the
        newest valid entry, or entry AT; its commits unpacked into the
        user's repository; (None, [], {}) when there is none or (not STRICT)
        the service cannot say."""
        try:
            data = self.svc('gitread', name=name, raw=True, at=str(at) if at is not None else None)
        except WtError:
            if strict:
                raise
            return None, [], {}
        nl = data.index(b'\n')
        got, pack = json.loads(data[:nl]), data[nl + 1:]
        if got.get('state') and pack:
            self.fetch_published()
            p = subprocess.run(['git', '-C', self.repo, 'unpack-objects', '-q'], input=pack, capture_output=True)
            if p.returncode:
                raise WtError(f'unpacking the engine state of {name} into {self.repo} failed: '
                              f'{p.stderr.decode(errors="replace").strip()}')
        return got.get('state'), got.get('history') or [], got.get('stamp') or {}

    @staticmethod
    def entry_text(st):
        return f'entry {st.get("seq")} appended at {st.get("time")} by pid {st.get("pid") or "?"}'

    def engine_copy(self, info):
        """`engine-copy: N entries, newest appended at T by pid P` and the
        entries themselves, for ls and status."""
        e = info.get('entries') or []
        if not e:
            return None, []
        return (f'{len(e)} entries, newest appended at {e[0].get("time")} by pid {e[0].get("pid") or "?"}',
                [{k: x.get(k) for k in ('seq', 'time', 'pid', 'head', 'branch')} for x in e[:10]])

    def engine_info(self, name):
        """The service's record of NAME's engine state (gitinfo), or None
        when the service has none or cannot say."""
        try:
            got = self.svc('gitinfo', name=name)[0]
        except WtError:
            return None
        return got if got.get('state') else None

    def audit(self, op, **fields):
        """One JSON line per worktree operation in the caller's audit log
        (<uppers>/audit.jsonl), as wt's log_file."""
        try:
            self.ensure_uppers()
            with open(os.path.join(self.uppers, 'audit.jsonl'), 'a') as f:
                f.write(json.dumps({'ts': datetime.datetime.now().isoformat(timespec='seconds'), 'pid': os.getpid(),
                                    'uid': os.getuid(), 'project': self.project, 'op': op, **fields},
                                   sort_keys=True, default=str) + '\n')
        except OSError as e:
            print(f'worktree: audit log: {e}', file=sys.stderr)

    def write_meta(self, name, meta):
        write_json(os.path.join(self.upper_dir(name), 'meta.json'), meta)

    # -- commands
    @holding_name_lock(60)
    def create(self, name, base_rev=None):
        if not NAME_RE.match(name):
            raise WtError(f'bad name {name!r}: use [A-Za-z0-9._-], at most 64 characters')
        engine_ref_base(name)  # its git state gets engine refs: refuse a name they cannot carry
        wt, upper = self.wt_path(name), self.upper_dir(name)
        if os.path.lexists(wt) or os.path.exists(upper):
            raise WtError(f'{wt} or {upper} exists; remove it first: worktree remove {name}')
        self.ensure_uppers()
        self.admit_space()
        tip = self.fetch_published()
        base = self.git('rev-parse', '--verify', f'{base_rev or tip}^{{commit}}').strip()
        chain = self.svc('ensure', base=base, name=name)[0]
        os.makedirs(os.path.join(upper, 'upper'))
        os.makedirs(os.path.join(upper, 'work'))
        registered = mounted = False
        try:
            # git refuses a non-empty target, so register the worktree on the
            # still-empty directory, keep its .git pointer in the upper layer,
            # then mount the overlay over it.  No checkout: the lowers already
            # hold BASE's tree, only the index is built.
            # Locked from the start: between the add and the mount the path has
            # no .git, and a concurrent `git worktree prune` (any remove) would
            # drop an unlocked registration (review2_concurrency under load).
            self.git('worktree', 'add', '--no-checkout', '--detach', '--lock', '--reason', LOCK_REASON, wt, base)
            registered = True
            os.rename(os.path.join(wt, '.git'), os.path.join(upper, 'upper', '.git'))
            self.mount(wt, chain['lowers'], upper)
            mounted = True
            self.git('reset', '-q', cwd=wt)
            dirty = self.git('status', '--porcelain', '--untracked-files=no', cwd=wt)
            if dirty:
                raise WtError(f'fresh worktree is not clean: {dirty.splitlines()[:3]}')
            engine_ref_base(name)
            self.write_meta(name, {'name': name, 'project': self.project, 'base': base, 'chain': chain['chain'],
                                   'lowers': chain['lowers'], 'worktree': wt, 'repo': self.repo,
                                   'created': datetime.datetime.now().isoformat(timespec='seconds')})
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
            self.svc('unregister', name=name)
            raise
        try:
            self.sync_engine_refs(name, wt)
        except WtError as e:
            # Never fails the create (gpt GS-G): the sync is pending (no
            # record of an accepted send) and the next one sends it whole.
            print(f'worktree: engine state of {name} not recorded yet ({e}); the next `worktree gitstate` sends it',
                  file=sys.stderr)
        self.audit('create', name=name, base=base, chain=chain['chain'], worktree=wt)
        return wt, base, chain

    def admit_space(self):
        """Refuse a new worktree (exit 75) while the worktree root's file
        system has less free space than the service's min_free_bytes: a full
        root's file system stops every build and worktree on it."""
        st = os.statvfs(self.info['root'])
        free = st.f_bavail * st.f_frsize
        need = int(self.info.get('min_free') or 0)
        if os.environ.get('OVERLAYFS_PIPELINE_TEST_FREE_BYTES'):
            free = int(os.environ['OVERLAYFS_PIPELINE_TEST_FREE_BYTES'])
        if free < need:
            raise Refusal(f'{self.info["root"]} has {free} bytes free, under min_free_bytes {need}: no new worktree '
                          'now; free space with `build-snapshotter worktree reap --apply` or `worktree remove NAME`')

    @holding_name_lock(60)
    def remove(self, name, discard=False):
        wt, upper = self.wt_path(name), self.upper_dir(name)
        meta = self.meta(name)
        if meta is None and not os.path.lexists(wt):
            raise WtError(f'no worktree {name}')
        state = self.mount_state(wt)
        if state != 'mounted' and not discard and os.path.isdir(os.path.join(upper, 'upper')):
            # R3: the check needs the worktree's view; without the mount an
            # existing upper may hold uncommitted work (release a6acc44
            # deleted it here: the check ran only when mounted).
            raise Refusal(f'{wt} is not mounted ({state}) and its upper {upper}/upper exists: it may hold '
                          f'uncommitted work. Mount it (`worktree recover {name}`) so it can be checked, '
                          f'or pass --discard')
        if state == 'mounted' and not discard:
            dirty = self.git('status', '--porcelain', cwd=wt)
            if dirty:
                raise WtError(f'{wt} has uncommitted changes ({len(dirty.splitlines())} paths); '
                              'commit them or pass --discard')
            work = self.unfinished_work(wt)
            if work:
                raise WtError(f'{wt} holds unsaved work ({work}); save it (commit and land, or push to a durable '
                              'ref) or pass --discard')
        if state == 'mounted':
            held = self.holders(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; leave it first')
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
            # Waited for: the daemon holds the mount's lockfile until it
            # exits, and the service refuses to unregister before that.
            self.detach_and_wait(wt)
        test_barrier(name, 'remove-unmounted')  # test hook: a watcher pass while unmounted
        self.keep_unsaved_head(name, wt)
        self.git('worktree', 'remove', '--force', wt, check=False)
        self.git('worktree', 'prune')
        shutil.rmtree(upper, ignore_errors=True)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', name=name)
        self.audit('remove', name=name, discard=discard, prior_state=state)

    def status(self, name):
        m = self.meta(name) or {}
        wt = self.wt_path(name)
        rec = {'name': name, 'base': m.get('base'), 'chain': m.get('chain'), 'worktree': wt,
               'mount': self.mount_state(wt)}
        lowers = m.get('lowers') or []
        rec['lowers'] = 'complete' if lowers and all(os.path.exists(l + '.json') for l in lowers) else 'missing'
        rec['depth'] = len(lowers)
        admin, locked = self.registration(wt)
        rec['registered'] = admin is not None
        rec['locked'] = locked
        if admin is not None and locked and not os.path.exists(self.upper_dir(name)) and not m:
            # R7: the store loss took its upper (and meta); what worktree ls
            # lists as lost.
            rec['health'] = f'lost (store cleared at {self.info.get("store_lost_at") or "an unknown time"})'
            return rec
        if admin is None and rec['mount'] != 'absent':
            # The registration was deleted behind our back (git worktree
            # remove/prune, rm of its admin directory). With an engine state
            # it is restorable (gpt GS-A); `remove --discard` would drop the
            # only working registration of its commits.
            rec['upper_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'upper'))
            info = self.engine_info(name)
            if info:
                rec['engine_state'] = {'head': info['state']['refs']['HEAD'], 'checked': info.get('checked')}
                rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)
                rec['health'] = (f'restorable: git registration gone; `worktree restore {name}` (or `worktree recover '
                                 f'{name}`) rebuilds it from the engine state of {info.get("checked")}')
            else:
                rec['health'] = f'orphaned: git registration gone and no engine state; run `worktree remove --discard {name}`'
            return rec
        top = os.path.join(self.upper_dir(name), 'upper')
        if rec['mount'] == 'absent' and admin is not None and os.path.isdir(top) and \
                not os.path.isfile(os.path.join(top, '.git')):
            # Unmounted, and its upper shows the contents were deleted
            # through the mount (the .git file is gone or whited out: a
            # whiteout is a character device of the same name).
            rec['top_level_whiteouts'] = self.top_whiteouts(top)
            rec['upper_bytes'] = dir_bytes(top)
            rec['health'] = (f'broken: {wt} is not mounted and its upper lost .git ({rec["top_level_whiteouts"]} '
                             f'top-level whiteouts: contents deleted through the mount); '
                             f'run `worktree remove --discard {name}`')
            return rec
        if rec['mount'] == 'mounted' and not os.path.lexists(os.path.join(wt, '.git')):
            # Registered, mounted, but the merged view lost its .git file: the
            # contents were deleted through the mount (an agent's `rm -rf` of
            # the worktree after git refused to remove the mountpoint, 22:47 to
            # 23:28 on 2026-12-03).  The upper then holds top-level whiteouts.
            top = os.path.join(self.upper_dir(name), 'upper')
            wh = sum(1 for e in os.scandir(top)
                     if e.name.startswith('.wh.') or
                     stat.S_ISCHR(e.stat(follow_symlinks=False).st_mode)) if os.path.isdir(top) else 0
            rec['top_level_whiteouts'] = wh
            rec['upper_bytes'] = dir_bytes(top)
            rec['health'] = (f'broken: {wt}/.git is missing from the merged view ({wh} top-level '
                             f'whiteouts: contents deleted through the mount); '
                             f'run `worktree remove --discard {name}`')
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
        rec['upper_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'upper'))
        rec['trash_bytes'] = dir_bytes(os.path.join(self.upper_dir(name), 'trash'))
        rec['engine_state_repo'] = self.info.get('private_repo')
        info = self.engine_info(name)
        if info:
            rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)
        healthy = rec['mount'] == 'mounted' and rec['lowers'] == 'complete' and admin is not None
        rec['health'] = (RESTORED if m.get('restored') else 'ok') if healthy else 'needs-recover'
        if m.get('restored'):
            rec['restored'] = m['restored']
        hours = float(self.info.get('idle_reap_hours') or 0)
        if healthy and hours:
            idle = self.idle_hours(name)
            rec['idle_hours'] = round(idle, 4)
            if idle >= hours:
                work = self.unfinished_work(wt) or self.trash_work_at(os.path.join(self.upper_dir(name), 'trash'))
                rec['idle'] = f'idle-with-work: {work}' if work else 'idle: reapable'
        return rec

    @staticmethod
    def top_whiteouts(top):
        try:
            return sum(1 for e in os.scandir(top)
                       if e.name.startswith('.wh.') or stat.S_ISCHR(e.stat(follow_symlinks=False).st_mode))
        except OSError:
            return 0  # unreadable: upper_work treats it as holding work

    def idle_hours(self, name):
        """Hours since anything in the worktree's upper changed (mtime or
        ctime of any entry, the upper itself included)."""
        newest = 0
        for dirpath, dirnames, filenames in os.walk(os.path.join(self.upper_dir(name), 'upper')):
            for n in [''] + dirnames + filenames:
                try:
                    st = os.lstat(os.path.join(dirpath, n))
                except OSError:
                    continue
                newest = max(newest, st.st_mtime, st.st_ctime)
        return (time.time() - newest) / 3600

    def trash_entries(self, name):
        """(removal time ns, path, file) of every file kept in the trash,
        newest first."""
        top = os.path.join(self.upper_dir(name), 'trash')
        out = []
        if not os.path.isdir(top):
            return out
        for stamp in os.listdir(top):
            ns = int(stamp.split('-', 1)[0]) if stamp.split('-', 1)[0].isdigit() else 0
            base = os.path.join(top, stamp)
            for dirpath, _, filenames in os.walk(base):
                for n in filenames:
                    full = os.path.join(dirpath, n)
                    out.append((ns, os.path.relpath(full, base), full))
        return sorted(out, reverse=True)

    def orphan_entries(self, orphan):
        """(rank, path, file) of a parked orphan (E2): the files its upper
        holds (whiteouts and the root .git pointer are not files of the
        work), ranked before the versions its trash keeps."""
        if orphan not in self.orphans():
            raise WtError(f'no orphaned upper {orphan!r} (worktree ls lists them)')
        top = os.path.join(self.uppers, orphan, 'upper')
        out = []
        for dirpath, _, filenames in os.walk(top):
            for n in filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                if stat.S_ISCHR(st.st_mode) or n.startswith('.wh.') or (dirpath == top and n == '.git'):
                    continue
                out.append((1 << 64, os.path.relpath(full, top), full))
        return sorted(out, reverse=True) + self.trash_entries(orphan)

    def discard_orphan(self, orphan):
        """Delete a parked orphan and its journal: the owner's explicit
        discard of exactly that orphan (R3a)."""
        if orphan not in self.orphans():
            raise WtError(f'no orphaned upper {orphan!r} (worktree ls lists them)')
        # Under the lock of the worktree it was parked from (undelete --orphan
        # and the reaper take the same one), and never while anything uses it:
        # a mount over it or a process inside it would lose its files.
        owner = orphan.split('.orphan-', 1)[0]
        self.name_lock(owner, 60)
        try:
            if orphan not in self.orphans():
                raise WtError(f'no orphaned upper {orphan!r} (worktree ls lists them)')
            path = os.path.join(self.uppers, orphan)
            mounts = fuse_mounts_of([path])
            with open('/proc/self/mountinfo') as f:
                mounts += [l.split()[4] for l in f if l.split()[4] == path or l.split()[4].startswith(path + '/')
                           or f'={path}/' in l or f'={path},' in l or f':{path}/' in l]
            unreadable = []
            held = self.holders_any_ns(path, unreadable)
            if mounts or held:
                raise Refusal(f'orphan {orphan} is in use: mounted by {mounts or "nothing"}, held by '
                              f'{held or "nothing"}; orphan-discard refused until they are gone')
            shutil.rmtree(path)
            journal = f'{path}.reaping.json'
            if os.path.exists(journal):
                os.remove(journal)
            self.audit('orphan-discarded', orphan=orphan,
                       holder_check=f'/proc scan, best effort: {len(unreadable)} processes of other uids or '
                                    f'non-dumpable ones could not be read')
        finally:
            self.name_unlock(owner)

    @holding_name_lock(60)
    def undelete(self, name, paths, orphan=None):
        """Restore files removed through the mount from the trash: the newest
        kept version of each PATH (all paths when none given) that is not in
        the worktree now, written through the mount. With ORPHAN, from that
        parked orphan instead (its upper's files, then its trash)."""
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; `worktree recover {name}` first')
        done, seen, refused = [], set(), []
        for ns, rel, full in (self.orphan_entries(orphan) if orphan else self.trash_entries(name)):
            if rel in seen or (paths and rel not in paths):
                continue
            seen.add(rel)
            # Every component below the worktree root is opened without
            # following symlinks (T4): a symlinked parent cannot lead the
            # restore outside the worktree.
            parent, base = (rel.rsplit('/', 1) if '/' in rel else ('', rel))
            try:
                root_fd = os.open(wt, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
                try:
                    d = beneath(root_fd, parent)
                finally:
                    os.close(root_fd)
            except (OSError, WtError) as e:
                refused.append(f'{rel} ({e})')
                continue
            try:
                try:
                    os.lstat(base, dir_fd=d)
                    continue  # exists again: never overwritten
                except FileNotFoundError:
                    pass
                if os.path.islink(full):
                    os.symlink(os.readlink(full), base, dir_fd=d)
                else:
                    st = os.lstat(full)
                    out = os.open(base, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, stat.S_IMODE(st.st_mode), dir_fd=d)
                    with open(full, 'rb') as src, os.fdopen(out, 'wb') as dst:
                        shutil.copyfileobj(src, dst)
                    os.utime(base, ns=(st.st_atime_ns, st.st_mtime_ns), dir_fd=d)
            finally:
                os.close(d)
            done.append(rel)
        missing = sorted(set(paths) - seen) if paths else []
        self.audit('undelete', name=name, restored=done, not_in_trash=missing, refused=refused,
                   **({'orphan': orphan} if orphan else {}))
        if refused:
            raise WtError(f'refused (a symlink or a missing directory in the path): {refused}; restored {len(done)}')
        if missing:
            raise WtError(f'not in the trash of {name}: {missing}; restored {len(done)}')
        return done

    def expire_trash(self, name, hours):
        """Remove trash older than HOURS (audited); returns the removed
        entries' paths."""
        top = os.path.join(self.upper_dir(name), 'trash')
        gone = []
        if not os.path.isdir(top):
            return gone
        limit = time.time_ns() - int(hours * 3600 * 10**9)
        for stamp in os.listdir(top):
            head = stamp.split('-', 1)[0]
            if head.isdigit() and int(head) < limit:
                for ns, rel, full in [(0, os.path.relpath(os.path.join(d, n), os.path.join(top, stamp)), None)
                                      for d, _, fs in os.walk(os.path.join(top, stamp)) for n in fs]:
                    gone.append(rel)
                shutil.rmtree(os.path.join(top, stamp), ignore_errors=True)
        if gone:
            self.audit('trash-expired', name=name, paths=gone[:50], count=len(gone))
        return gone

    def upper_work(self, name):
        return (self.upper_work_at(os.path.join(self.upper_dir(name), 'upper'))
                or self.trash_work_at(os.path.join(self.upper_dir(name), 'trash')))

    @staticmethod
    def trash_work_at(trash):
        """Unexpired trash is work (T5): files removed through the mount that
        can still be restored."""
        n = sum(len(fs) for _, _, fs in os.walk(trash)) if os.path.isdir(trash) else 0
        return f'{n} files in the trash (restorable with worktree undelete)' if n else ''

    def upper_work_at(self, top):
        """What of an agent's work the upper TOP holds ('' when nothing): any
        regular file, symlink or directory content other than the root .git
        pointer and whiteouts (character devices or .wh. files)."""
        found, errors = [], []
        for dirpath, dirnames, filenames in os.walk(top, onerror=errors.append):
            for n in filenames:
                full = os.path.join(dirpath, n)
                try:
                    st = os.lstat(full)
                except OSError as e:
                    errors.append(e)
                    continue
                if stat.S_ISCHR(st.st_mode) or n.startswith('.wh.'):
                    continue
                if dirpath == top and n == '.git':
                    continue
                found.append(os.path.relpath(full, top))
        if errors:
            # Never deletable when it cannot be read completely (G3).
            return f'parts of the upper are not readable ({errors[0]}): treated as holding work'
        return f'{len(found)} files, e.g. {found[:3]}' if found else ''

    def unfinished_work(self, wt):
        """'' when the worktree holds nothing that is not saved elsewhere (R3);
        else what is unfinished. Work is any of: a change or an untracked or
        ignored file (git status, submodules included); an edit hidden by
        assume-unchanged or skip-worktree; an operation in progress (merge,
        rebase, cherry-pick, revert, bisect); a note on HEAD; a stash entry
        based on HEAD's history, or based on a commit no durable ref holds
        (its worktree cannot be told); a HEAD not contained in a durable ref
        (the published ref or worktree.durable_refs), checked by OID."""
        env = dict(os.environ, GIT_OPTIONAL_LOCKS='0')
        st = self.git('status', '--porcelain', '--untracked-files=all', '--ignored=matching', '--ignore-submodules=none',
                      cwd=wt, env=env)
        if st.strip():
            return f'{len(st.splitlines())} changed, untracked or ignored paths'
        hidden = []
        stage = {l.split('\t', 1)[1]: l.split()[1] for l in self.git('ls-files', '-s', '-z', cwd=wt, env=env).split('\0') if '\t' in l}
        for entry in self.git('ls-files', '-v', '-z', cwd=wt, env=env).split('\0'):
            if len(entry) > 2 and (entry[0].islower() or entry[0] == 'S'):
                path = entry[2:]
                full = os.path.join(wt, path)
                if os.path.lexists(full) and os.path.isfile(full) and hash_paths([full], self.repo)[0] != stage.get(path):
                    hidden.append(path)
        if hidden:
            return f'{len(hidden)} edits hidden by assume-unchanged or skip-worktree, e.g. {hidden[:3]}'
        gitdir = self.git('rev-parse', '--absolute-git-dir', cwd=wt).strip()
        busy = [n for n in ('MERGE_HEAD', 'rebase-merge', 'rebase-apply', 'CHERRY_PICK_HEAD', 'REVERT_HEAD', 'BISECT_LOG')
                if os.path.exists(os.path.join(gitdir, n))]
        if busy:
            return f'an operation in progress ({", ".join(busy)})'
        head = self.git('rev-parse', 'HEAD', cwd=wt).strip()
        if subprocess.run(['git', '-C', wt, 'notes', 'list', head], capture_output=True, env=env).stdout.strip():
            return 'a note on HEAD'
        durable = self.durable_oids()

        def contained(commit):
            return any(subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', commit, oid],
                                      capture_output=True).returncode == 0 for oid in durable)
        for line in self.git('stash', 'list', '--format=%H %P', cwd=wt).splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            base = parts[1]
            mine = subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', base, head],
                                  capture_output=True).returncode == 0
            if mine or not contained(base):
                return 'a stash' + ('' if mine else ' of unknown origin (its base is in no durable ref)')
        if not contained(head):
            return f'HEAD {head[:12]} is not contained in a durable ref (the published ref or worktree.durable_refs)'
        # Per-worktree refs (T6): refs/worktree/* exist only here.
        for line in self.git('for-each-ref', '--format=%(objectname) %(refname)', 'refs/worktree', cwd=wt, env=env).splitlines():
            oid, ref = line.split(' ', 1)
            if not contained(oid):
                return f'{ref} ({oid[:12]}) is in no durable ref'
        # Commits only the worktree's HEAD reflog still reaches (amended,
        # reset away) are work while git keeps the entry (E3): every entry
        # present counts, so one past gc.reflogExpire that no gc has pruned
        # yet still keeps the worktree. One rev-list for all of them: a
        # commit reachable from the reflog and from no durable OID.
        logged = list(dict.fromkeys(self.git('reflog', 'show', '--format=%H', 'HEAD', cwd=wt, env=env, check=False).split()))
        if logged:
            r = subprocess.run(['git', '-C', self.repo, 'rev-list', '--max-count=1', '--stdin'],
                               input='\n'.join(logged + ['^' + o for o in durable]) + '\n', capture_output=True, text=True)
            if r.returncode or r.stdout.strip():
                return f'a commit {(r.stdout.strip() or "?")[:12]} only the reflog of HEAD reaches' + (
                    f' (rev-list failed: {r.stderr.strip()[:200]})' if r.returncode else '')
        # The worktree's own submodule repositories (T6, E3): every commit its
        # refs, HEAD and reflog reach must be in what its remote (by URL, via
        # ls-remote; a local refs/remotes/* is not evidence) has.
        modules = os.path.join(gitdir, 'modules')
        for dirpath, dirnames, filenames in os.walk(modules) if os.path.isdir(modules) else []:
            if 'HEAD' in filenames and 'objects' in dirnames:
                dirnames[:] = [d for d in dirnames if d == 'modules']
                rel = os.path.relpath(dirpath, modules)
                url = run_git(dirpath, 'config', '--get', 'remote.origin.url', check=False).strip()
                # The remote's tips this repository has the objects of (a tip
                # it lacks cannot vouch for anything here).
                remote = []
                if url:
                    r = subprocess.run(['git', '-C', dirpath, 'ls-remote', url], capture_output=True, text=True)
                    tips = {l.split('\t')[0] for l in r.stdout.splitlines()} if r.returncode == 0 else set()
                    remote = [t for t in tips if subprocess.run(['git', '-C', dirpath, 'cat-file', '-e', f'{t}^{{commit}}'],
                                                                capture_output=True).returncode == 0]
                local = run_git(dirpath, 'for-each-ref', '--format=%(objectname)', 'refs/heads', 'refs/tags', check=False).split()
                local += run_git(dirpath, 'reflog', '--format=%H', check=False).split()
                head_oid = run_git(dirpath, 'rev-parse', '--verify', '-q', 'HEAD', check=False).strip()
                local = list(dict.fromkeys(local + ([head_oid] if head_oid else [])))
                if local:
                    r = subprocess.run(['git', '-C', dirpath, 'rev-list', '--max-count=1', '--stdin'],
                                       input='\n'.join(local + ['^' + t for t in remote]) + '\n', capture_output=True, text=True)
                    if r.returncode or r.stdout.strip():
                        return (f'a commit {(r.stdout.strip() or local[0])[:12]} of the submodule repository {rel} '
                                f'is not on its remote ({url or "none"})')
        return ''

    def durable_oids(self):
        """OIDs of the durable refs (the published ref, worktree.durable_refs),
        read by ls-remote from the canonical repository and fetched here."""
        durable = []
        for ref in [self.info['ref']] + list(self.info.get('durable_refs') or []):
            r = subprocess.run(['git', '-C', self.repo, '-c', f'safe.directory={self.info["repo"]}', 'ls-remote',
                                self.info['repo'], ref], capture_output=True, text=True)
            oid = r.stdout.split('\t', 1)[0].strip() if r.returncode == 0 else ''
            if oid:
                subprocess.run(['git', '-C', self.repo, '-c', f'safe.directory={self.info["repo"]}', 'fetch', '-q', '--no-tags',
                                '--no-write-fetch-head', self.info['repo'], oid], capture_output=True)
                durable.append(oid)
        return durable

    def keep_unsaved_head(self, name, wt):
        """R3: before a registration goes, every commit it alone records stays
        reachable: its HEAD and each commit of its HEAD reflog that no durable
        ref contains get refs/overlayfs-pipeline/lost/<name>/<oid12> in the
        user's repository (one ref per commit: a reused name never overwrites
        an earlier loss's ref). After the upper is lost the registration (its
        HEAD and logs/HEAD, on disk) is the only record of those commits.
        Returns the refs written."""
        admin, _ = self.registration(wt)
        cands = []
        if admin is None:
            # The registration is gone (its admin directory deleted): the
            # engine state is then the only record of its commits (gpt GS-A).
            state, _, _ = self.engine_read(name)
            if state:
                cands = list(state['refs'].values()) + list(state.get('reflog') or [])
        else:
            head = subprocess.run(['git', '--git-dir', admin, 'rev-parse', '--verify', '-q', 'HEAD'],
                                  capture_output=True, text=True).stdout.strip()
            if head:
                cands.append(head)
            log = os.path.join(admin, 'logs', 'HEAD')
            if os.path.exists(log):
                for line in open(log, errors='replace'):
                    for oid in line.split()[:2]:
                        if len(oid) == 40 and oid.strip('0'):
                            cands.append(oid)
        cands = [c for c in dict.fromkeys(cands)
                 if subprocess.run(['git', '-C', self.repo, 'cat-file', '-e', f'{c}^{{commit}}'], capture_output=True).returncode == 0]
        if not cands:
            return []
        durable = self.durable_oids()
        refs = []
        for c in cands:
            if any(subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', c, d],
                                  capture_output=True).returncode == 0 for d in durable):
                continue
            ref = f'refs/overlayfs-pipeline/lost/{name}/{c[:12]}'
            self.git('update-ref', ref, c)
            refs.append(ref)
        if refs:
            self.audit('head-kept', name=name, refs=refs)
        return refs

    @holding_name_lock(0)
    def reap_remove(self, name, kind):
        """Remove a worktree the reaper planned to remove (KIND: 'idle' or
        'damaged'), deciding on a frozen copy (M1, M2): the mount is detached
        and its daemon gone, so nothing writes through it; the upper is then
        moved aside atomically, so nothing writes into it by its path; only
        the moved copy is checked again, and the worktree is put back (and
        remounted) when it holds any work. Raises WtError when kept."""
        wt, upper_dir = self.wt_path(name), self.upper_dir(name)
        m = self.meta(name) or {}
        test_barrier(name, 'plan')  # test hook: work may appear after the plan
        was_mounted = self.mount_state(wt) != 'absent'
        if was_mounted:
            self.detach_and_wait(wt)
        aside = f'{upper_dir}.reaping-{os.getpid()}'
        # Journaled before the move (T7, R4): a reaper killed at any point is
        # finished or undone by the next one (restore_reaping).
        journal = f'{upper_dir}.reaping.json'
        write_json(journal, {'name': name, 'aside': aside, 'phase': 'frozen', 'worktree': wt})
        os.rename(upper_dir, aside)
        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-frozen':
            os.kill(os.getpid(), 9)
        test_barrier(name, 'frozen')  # test hook: writes attempted while frozen
        try:
            work = self.trash_work_at(os.path.join(aside, 'trash'))
            if not work and kind == 'idle':
                # Committed files live in the upper too: only git decides.
                work = self.frozen_unfinished_work(name, aside, m['lowers'])
            elif not work:
                work = self.upper_work_at(os.path.join(aside, 'upper'))
            # Anything written by path while the mount was detached landed on
            # the bare mountpoint: work too.
            if not work and os.path.isdir(wt) and os.listdir(wt):
                work = f'{len(os.listdir(wt))} entries written while it was frozen'
        except Exception as e:
            work = f'the check failed: {e}'
        if work:
            os.rename(aside, upper_dir)
            os.remove(journal)
            if was_mounted:
                self.clear_mountpoint({'name': name}, wt, into_upper=os.path.join(upper_dir, 'upper'))
                self.mount(wt, m['lowers'], upper_dir)
            raise WtError(f'not removed: {work}')
        write_json(journal, {'name': name, 'aside': aside, 'phase': 'deleting', 'worktree': wt})
        test_barrier(name, 'decided')  # test hook: writes by path after the decision
        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-deleting':
            os.kill(os.getpid(), 9)
        self.keep_unsaved_head(name, wt)
        self.git('worktree', 'unlock', wt, check=False)
        self.git('worktree', 'remove', '--force', wt, check=False)
        self.git('worktree', 'prune')
        shutil.rmtree(aside, ignore_errors=True)
        if os.path.isdir(wt) and not os.listdir(wt):
            os.rmdir(wt)
        self.svc('unregister', name=name)
        os.remove(journal)
        self.audit('remove', name=name, discard=True, reaped=kind)

    def frozen_unfinished_work(self, name, aside, lowers):
        """unfinished_work of the frozen worktree: its moved upper and its
        lowers mounted read-only at a private mountpoint (git reads the
        index and the repository through the .git pointer)."""
        at = f'{aside}.view'
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [os.path.join(aside, 'upper')] + lowers, None, None, at,
                 os.path.join(aside, 'frozen.log'), threads=FUSE_THREADS)
        try:
            # Only uncommitted-state checks read the worktree; work done.
            return self.unfinished_work(at)
        finally:
            self.detach_and_wait(at)
            os.rmdir(at)

    def restore_reaping(self):
        """Finish or undo reaper removals a crash interrupted (T7): a frozen
        one is put back (the watcher then remounts it); one past its decision
        is completed. Returns what it did."""
        done = []
        if not os.path.isdir(self.uppers):
            return done
        for e in sorted(os.listdir(self.uppers)):
            if not e.endswith('.reaping.json'):
                continue
            j = json.load(open(os.path.join(self.uppers, e)))
            name, aside, upper_dir = j['name'], j['aside'], self.upper_dir(j['name'])
            try:
                self.name_lock(name, 0)  # the name's lock too (order: reaper lock, then the name's)
            except Refusal:
                done.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                continue
            try:
                self.restore_one(j, e, name, aside, upper_dir, done)
            finally:
                self.name_unlock(name)
        return done

    def restore_one(self, j, e, name, aside, upper_dir, done):
        if j['phase'] == 'parked':
            # The journal stays with its orphan until `worktree orphan-discard`.
            # A park a crash interrupted (journal written, upper not moved
            # yet) is finished here.
            if os.path.isdir(aside) and not os.path.exists(j['orphan']):
                os.rename(aside, j['orphan'])
                done.append({'name': name, 'action': 'restore', 'parked': j['orphan'],
                             'restored': f'parked as {os.path.basename(j["orphan"])} (the name is in use again)'})
                self.audit('reaping-parked', **done[-1])
            return done
        if j['phase'] == 'frozen':
            parked = [p for p in self.parked_journals() if p.get('aside') == aside]
            if parked and not os.path.isdir(aside):
                # Parked by an earlier pass that was killed before it removed
                # this journal: the orphan's journal is the record now.
                os.remove(os.path.join(self.uppers, e))
                return done
            if os.path.isdir(aside) and not os.path.exists(upper_dir):
                os.rename(aside, upper_dir)
                done.append({'name': name, 'action': 'restore', 'restored': 'put back (was frozen)'})
            elif os.path.isdir(aside):
                # The name was used again meanwhile (E2): the frozen upper is
                # not put back over the new worktree and not deleted. It is
                # parked as a named orphan that `worktree ls` lists, `worktree
                # undelete NAME --orphan ORPHAN` restores from and only
                # `worktree orphan-discard ORPHAN` deletes. Order: the
                # orphan's journal, the move, then this journal goes.
                orphan = os.path.join(self.uppers, f'{name}.orphan-{datetime.datetime.now():%Y%m%d-%H%M%S}-{os.getpid()}')
                write_json(f'{orphan}.reaping.json', {**j, 'phase': 'parked', 'orphan': orphan})
                if os.environ.get('WT_TEST_KILL_AT') == 'parking':
                    os.kill(os.getpid(), 9)
                os.rename(aside, orphan)
                os.remove(os.path.join(self.uppers, e))
                done.append({'name': name, 'action': 'restore', 'parked': orphan,
                             'restored': f'parked as {os.path.basename(orphan)} (the name is in use again)'})
                self.audit('reaping-parked', **done[-1])
                return done
            else:
                done.append({'name': name, 'action': 'restore', 'restored': 'nothing to put back (the frozen upper is gone)'})
        else:
            wt = j['worktree']
            self.keep_unsaved_head(name, wt)
            self.git('worktree', 'unlock', wt, check=False)
            self.git('worktree', 'remove', '--force', wt, check=False)
            self.git('worktree', 'prune')
            shutil.rmtree(aside, ignore_errors=True)
            if os.path.isdir(wt) and not os.listdir(wt):
                os.rmdir(wt)
            self.svc('unregister', name=name)
            done.append({'name': name, 'action': 'restore', 'restored': 'removal completed (was deleting)'})
        os.remove(os.path.join(self.uppers, e))
        self.audit('reaping-restored', **done[-1])
        return done

    def parked_journals(self):
        out = []
        for e in os.listdir(self.uppers):
            if '.orphan-' in e and e.endswith('.reaping.json'):
                try:
                    out.append(json.load(open(os.path.join(self.uppers, e))))
                except (OSError, ValueError):
                    continue
        return out

    def forward_evictions(self, name):
        """Evictions the mount made to stay within trash_max (its trash.log):
        recorded in the service's log (the record) and the caller's audit log,
        then the log is cleared."""
        log = os.path.join(self.upper_dir(name), 'trash.log')
        if not os.path.exists(log):
            return
        for line in open(log).read().splitlines():
            try:
                ev = json.loads(line)
            except ValueError:
                continue
            self.audit('trash-evicted', name=name, **ev)
            try:
                self.svc('event', name=name, event='trash-evicted', entry=str(ev.get('evicted', '')),
                         bytes=str(ev.get('bytes', 0)))
            except WtError as e:
                print(f'worktree: recording an eviction in the service log failed: {e}', file=sys.stderr)
        os.remove(log)

    def reap_mounts(self, apply):
        """The cheap part of the reaper (every 60 s): no git, no walk of an
        upper; only mountinfo and a statvfs probe. A registered worktree whose
        mount is gone or whose FUSE daemon died (ENOTCONN) is remounted. A
        worktree whose lock is held (an operation on it is running) is left
        alone; the state is checked again under the lock."""
        out = []
        reaper = self.reaper_lock() if apply else None
        try:
            if apply:
                out += self.restore_reaping()
            for name in self.names():
                wt = self.wt_path(name)
                if self.mount_state(wt) == 'mounted' and not os.path.exists(os.path.join(self.upper_dir(name), 'trash.log')):
                    continue
                try:
                    self.name_lock(name, 0)
                except Refusal:
                    out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                    continue
                try:
                    if self.meta(name) is None:
                        continue  # removed meanwhile
                    if apply:
                        self.forward_evictions(name)
                    state = self.mount_state(wt)
                    if state == 'mounted':
                        continue
                    entry = {'name': name, 'mount': state, 'action': 'remount'}
                    if not os.path.isfile(os.path.join(self.upper_dir(name), 'upper', '.git')):
                        # Damaged (R5): its upper lost the .git pointer. Remounting
                        # would show a view without its repository; the full reaper
                        # decides (keep the upper with work, or unregister it empty).
                        entry.update(action=None, damaged='upper lost .git; left to the full reaper')
                        out.append(entry)
                        continue
                    if apply:
                        try:
                            entry['result'] = self.recover(name)
                        except Exception as e:  # one worktree never stops the pass
                            entry['error'] = str(e)
                        self.audit('reap-mounts', **entry)
                    out.append(entry)
                finally:
                    self.name_unlock(name)
        finally:
            if reaper is not None:
                os.close(reaper)
        return out

    def reap(self, apply):
        """The caller's worktree housekeeping (run by its reaper timer):
        broken ones (contents deleted through the mount, registration gone)
        are discarded; ones whose FUSE daemon died, or that are not mounted,
        are remounted; with worktree.idle_reap_hours, idle ones that nobody
        holds and that hold no unfinished work are removed. Every action goes
        to the audit log. Layers they used are collected by the service's own
        maintenance (gc every reap interval). Deletion follows R3: a damaged
        worktree's upper goes only when it holds no work at all; an idle one
        only when clean (no untracked file, no stash) with HEAD an ancestor
        of a durable ref (the published ref or worktree.durable_refs),
        checked by OID right before removal."""
        out = []
        hours = float(self.info.get('trash_hours') if self.info.get('trash_hours') is not None else 24)
        reaper = self.reaper_lock() if apply else None
        try:
            if apply:
                out += self.restore_reaping()
            for name in self.names():
                if apply:
                    # Under the worktree's lock (W1): a worktree something else
                    # is changing is left for the next pass.
                    try:
                        self.name_lock(name, 0)
                    except Refusal:
                        out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})
                        continue
                try:
                    if apply and self.meta(name) is None:
                        continue  # removed meanwhile
                    entry = self.reap_one(name, hours, apply)
                except Exception as e:  # one worktree never stops the pass (W2)
                    entry = {'name': name, 'action': None, 'error': f'{type(e).__name__}: {e}'}
                    if apply:
                        self.audit('reap', **entry)
                finally:
                    if apply:
                        self.name_unlock(name)
                out.append(entry)
        finally:
            if reaper is not None:
                os.close(reaper)
        return out

    def reap_one(self, name, hours, apply):
        if apply:
            self.expire_trash(name, hours)
            self.forward_evictions(name)
        rec = self.status(name)
        wt, health = rec['worktree'], rec['health']
        action = None
        if health.startswith('restorable'):
            action = 'restore'
        elif health.startswith('broken') or health.startswith('orphaned'):
            # Damaged (R5): its upper is kept (R3) unless it provably holds
            # no work: no file but the .git pointer and whiteouts.
            work = self.upper_work(name)
            action = 'unregister-empty' if not work else None
            rec['damaged'] = f'damaged, upper kept: {work}' if work else 'damaged, upper empty of work'
        elif rec['mount'] in ('stale', 'absent') and rec['registered']:
            action = 'remount'
        elif rec.get('idle') == 'idle: reapable':
            held = self.holders_any_ns(wt)
            action = 'remove-idle' if not held else None
            if held:
                rec['idle'] = f'idle but held by {", ".join(held)}'
        if action is None and health in ('ok', RESTORED) and not self.holders_any_ns(wt):
            action = 'rechain'  # onto the newest base, only if nothing served changes (S4)
        entry = {'name': name, 'health': health, 'idle': rec.get('idle'), 'action': action}
        if rec.get('damaged'):
            entry['damaged'] = rec['damaged']
        if action and apply:
            try:
                if action == 'remount':
                    entry['result'] = self.recover(name)
                elif action == 'restore':
                    entry['result'] = {k: v for k, v in self.restore(name).items()
                                       if k in ('as_of', 'head', 'lost', 'refs_changed_after')}
                elif action == 'rechain':
                    entry['result'] = self.remount(name, rechain=True)
                elif action == 'remove-idle':
                    self.reap_remove(name, 'idle')
                    entry['result'] = 'removed'
                else:
                    self.reap_remove(name, 'damaged')
                    entry['result'] = 'removed'
            except WtError as e:
                # A refused rechain is an outcome, not a failure.
                entry['refused' if action == 'rechain' else 'error'] = str(e)
            self.audit('reap', **entry)
        return entry

    def reaper_units(self, interval, mounts_interval='60s', gitstate_interval='5min'):
        """systemd user units for this project, as the caller: a cheap one
        (`reap --mounts-only --apply`, every MOUNTS_INTERVAL) that remounts
        gone or dead mounts, the engine state sync (`gitstate --all`, every
        GITSTATE_INTERVAL; its own timer so the watcher stays cheap), and the
        full reaper (`reap --apply`, every INTERVAL: idle worktrees, trash
        expiry, rechain)."""
        exe = os.environ.get('BUILD_SNAPSHOTTER', 'build-snapshotter')
        env = ''.join(f'Environment={k}={os.environ[k]}\n' for k in ('BUILD_SNAPSHOTTER_CONTROL', 'OVERLAYFS_PIPELINE_FUSE',
                                                                      'OVERLAYFS_PIPELINE_WT_UPPERS') if os.environ.get(k))
        units = []
        for suffix, args, every in (('mounts', 'reap --mounts-only --apply', mounts_interval),
                                    ('gitstate', 'gitstate --all', gitstate_interval), ('', 'reap --apply', interval)):
            unit = f'overlayfs-pipeline-reap-{self.project}' + (f'-{suffix}' if suffix else '')
            what = {'mounts': 'mount watcher', 'gitstate': 'engine git state sync'}.get(suffix, 'worktree reaper')
            service = (f'[Unit]\nDescription=overlayfs-pipeline {what} ({self.project})\n\n[Service]\nType=oneshot\n'
                       f'WorkingDirectory={self.repo}\n{env}'
                       f'TimeoutStartSec={"50s" if suffix else "30min"}\n'
                       f'ExecStart={exe} worktree --project {self.project} {args}\n')
            timer = (f'[Unit]\nDescription=overlayfs-pipeline {what} ({self.project})\n\n[Timer]\n'
                     f'OnBootSec=1min\nOnUnitInactiveSec={every}\nAccuracySec=5s\n\n[Install]\nWantedBy=timers.target\n')
            units.append((unit, service, timer))
        return units

    @holding_name_lock(60)
    def recover(self, name):
        """Remount a worktree whose daemon died, or finish or undo an import a
        crash interrupted (from its journal).  A remount must show the same
        state: the upper is fingerprinted before and after, and git must
        still read the worktree."""
        done = self.recover_import(name)
        if done is not None:
            self.audit('recover', name=name, result=done)
            return done
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        state = self.mount_state(wt)
        admin, locked = self.registration(wt)
        if admin is None:
            if self.engine_info(name):
                # gpt GS-A: the registration is restorable; recover does it.
                rec = self.restore(name)
                return f'restored from the engine state as of {rec["as_of"]} (lost: {[c[:12] for c in rec["lost"]]})'
            raise WtError(f'{wt} has no git registration (git worktree remove/prune ran on it) and no engine state; '
                          f'nothing to recover: worktree remove --discard {name}')
        if not locked:
            # Worktrees made before the lock existed.
            self.lock_worktree(wt)
        if state == 'mounted':
            self.try_sync(name, wt)
            return 'already-mounted' + ('' if locked else ', locked')
        if state == 'stale':
            # Before any unregister: the dead mount is still in the mount
            # table with the device the service recorded for it.
            subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True)
        if not all(os.path.exists(l + '.json') for l in m['lowers']):
            # The chain is gone (never while registered; an operator may have
            # removed it): another chain of the same commit gives the same view.
            self.svc('unregister', name=name)
            chain = self.svc('ensure', base=m['base'], name=name)[0]
            m.update(chain=chain['chain'], lowers=chain['lowers'])
            self.write_meta(name, m)
        os.makedirs(wt, exist_ok=True)
        if os.listdir(wt):
            raise WtError(f'{wt} is not empty and not mounted; inspect it before recovering')
        upper = os.path.join(self.upper_dir(name), 'upper')
        before = self.fingerprint(upper)
        self.mount(wt, m['lowers'], self.upper_dir(name))
        problems = []
        if self.fingerprint(upper) != before:
            problems.append('the upper changed while it was remounted')
        if not os.path.lexists(os.path.join(wt, '.git')):
            problems.append('.git is missing from the remounted view')
        elif subprocess.run(['git', '-C', wt, 'rev-parse', '--verify', 'HEAD'], capture_output=True,
                            env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).returncode:
            problems.append('git cannot read HEAD in the remounted view')
        self.audit('recover', name=name, prior_state=state, problems=problems)
        if problems:
            raise WtError(f'{wt} remounted (was {state}) but: {"; ".join(problems)}')
        self.try_sync(name, wt)
        return f'remounted (was {state})'

    @holding_name_lock(60)
    def restore(self, name, at=None):
        """Rebuild the git registration of worktree NAME (its admin directory
        <repo>/.git/worktrees/<id>: gitdir, commondir, HEAD, lock,
        refs/worktree/*, a fresh index) from its engine refs when the admin
        directory is missing or damaged. The state is the one of the last
        engine check (as_of); what changed after it is reported, never
        silently dropped: commits no ref reaches that descend from a recorded
        commit or were made after as_of (kept as
        refs/overlayfs-pipeline/lost/<name>/<oid12>), and branches whose
        reflog moved after as_of with the commits the restored HEAD does not
        reach. Only the admin directory the engine recorded is written; the
        .git pointer in the upper (agent-writable) must name it.
        Writes in the user's repository: <common>/worktrees/<recorded id>/,
        <common>/overlayfs-pipeline-damaged/<id>-<ns> (a damaged directory
        moved aside), objects (the published line, the engine refs' commits),
        refs/heads/<branch> when the recorded branch no longer exists, and
        refs/overlayfs-pipeline/lost/<name>/<oid12>."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        admin, _ = self.registration(wt)
        if admin is not None and run_git(self.repo, '--git-dir', admin, 'rev-parse', '--verify', '-q', 'HEAD^{commit}',
                                         check=False).strip():
            raise WtError(f'the git registration of {wt} ({admin}) is intact; nothing to restore')
        state, history, stamp = self.engine_read(name, strict=True, at=at)
        if not state or not NAME_RE.match(state.get('admin') or ''):
            raise WtError(f'{name} has no engine state in the service; its git state cannot be rebuilt')
        engine = state['refs']
        common = self.git('rev-parse', '--path-format=absolute', '--git-common-dir').strip()
        worktrees = os.path.join(common, 'worktrees')
        target = os.path.join(worktrees, state['admin'])
        # The .git pointer lives in the upper, which the agent can write:
        # it must name the recorded directory, never decide it.
        try:
            with open(os.path.join(self.upper_dir(name), 'upper', '.git')) as f:
                line = f.read().strip()
        except OSError as e:
            raise WtError(f'the .git pointer of {name} cannot be read ({e}); restore refused')
        named = os.path.normpath(line.split(':', 1)[1].strip()) if line.startswith('gitdir:') else line
        if named != target:
            raise WtError(f'the .git pointer of {name} names {named}, but the engine recorded {target}; restore refused '
                          '(it never writes an admin directory the pointer chooses)')
        if admin is not None and admin != target:
            raise WtError(f'{wt} is registered in {admin}, not in the recorded {target}; restore refused')
        survived = []
        if os.path.lexists(target):
            try:
                owner = open(os.path.join(target, 'gitdir')).read().strip()
            except OSError:
                owner = None
            if owner not in (None, os.path.join(wt, '.git')):
                raise WtError(f'{target} is the admin directory of {owner}, not of {wt}; restore refused')
            # Damaged and ours: kept aside, outside worktrees/ (prune would
            # delete it there); its reflog still tells what HEAD reached.
            keep = os.path.join(common, 'overlayfs-pipeline-damaged')
            os.makedirs(keep, exist_ok=True)
            aside = os.path.join(keep, f'{os.path.basename(target)}-{time.time_ns()}')
            os.rename(target, aside)
            survived = self.reflog_commits(os.path.join(aside, 'logs', 'HEAD'))
        head = engine['HEAD']
        branch = next((leaf[len('branch/'):] for leaf in engine if leaf.startswith('branch/')), None)
        os.makedirs(target)
        with open(os.path.join(target, 'gitdir'), 'w') as f:
            f.write(os.path.join(wt, '.git') + '\n')
        with open(os.path.join(target, 'commondir'), 'w') as f:
            f.write('../..\n')
        with open(os.path.join(target, 'HEAD'), 'w') as f:
            f.write(f'ref: {branch}\n' if branch else f'{head}\n')
        branch_note = None
        if branch:
            tip = self.git('rev-parse', '--verify', '-q', f'{branch}^{{commit}}', check=False).strip()
            if not tip:
                self.git('update-ref', branch, head)
                branch_note = f'{branch} recreated at {head[:12]}'
            elif tip != head:
                branch_note = f'{branch} is at {tip[:12]}, not at the engine copy {head[:12]}; HEAD follows the branch'
        gd = ['--git-dir', target]
        for leaf, oid in sorted(engine.items()):
            if leaf.startswith('refs/worktree/'):
                run_git(self.repo, *gd, 'update-ref', leaf, oid)
        self.lock_worktree(wt)
        if self.mount_state(wt) != 'mounted':
            self.recover(name)
        self.git('reset', '-q', cwd=wt)  # a fresh index from HEAD; the files stay as they are
        now = self.git('rev-parse', 'HEAD', cwd=wt).strip()
        since = float(stamp.get('checked_ts') or 0)
        # Lost (gpt GS-B): only commits THIS registration reached, as the
        # engine recorded them (HEAD, refs/worktree/*, its HEAD reflog) or
        # as the surviving reflog of its damaged admin directory shows them,
        # that no ref and no worktree HEAD reaches now. Commits of other
        # worktrees of the shared repository are never candidates; a commit
        # made after the last check and recorded nowhere cannot be seen.
        cands = [c for c in dict.fromkeys(list(engine.values()) + list(state.get('reflog') or []) + survived)
                 if OID_RE.match(c)]
        lost = []
        if cands:
            p = subprocess.run(['git', '-C', self.repo, 'rev-list', '--stdin', '--not', '--all'],
                               input=''.join(f'{c}\n' for c in cands), capture_output=True, text=True)
            unreached = set(p.stdout.split()) if p.returncode == 0 else set()
            lost = [c for c in cands if c in unreached]
        for c in lost:
            self.git('update-ref', f'refs/overlayfs-pipeline/lost/{name}/{c[:12]}', c)
        # Branches moved after the last check: from their reflogs (shared by
        # every worktree of the repository, so another worktree's moves are
        # listed too: these are candidates, not proven work of NAME).
        moved = {}
        logs = os.path.join(common, 'logs', 'refs', 'heads')
        for dirpath, _, files in os.walk(logs):
            for fn in files:
                ref = 'refs/heads/' + os.path.relpath(os.path.join(dirpath, fn), logs)
                after = []
                for l in open(os.path.join(dirpath, fn), errors='replace'):
                    meta_ = l.split('\t', 1)[0].split()
                    if len(meta_) >= 2 and meta_[-2].isdigit() and int(meta_[-2]) >= since - 1:
                        after.append(l.split('\t', 1)[1].strip() if '\t' in l else '')
                tip = self.git('rev-parse', '--verify', '-q', f'{ref}^{{commit}}', check=False).strip()
                if after and tip:
                    moved[ref] = {'tip': tip, 'reflog_after': after[-5:],
                                  'commits_not_in_restored_head': self.git('rev-list', '--max-count=100', tip, f'^{now}').split()}
        when_text = stamp.get('checked') or 'an unknown time'
        rec = {'name': name, 'restored': RESTORED, 'entry': self.entry_text(state), 'admin': target, 'head': now, 'engine_head': head, 'branch': branch,
               'branch_note': branch_note, 'worktree_refs': sorted(l for l in engine if l.startswith('refs/worktree/')),
               'as_of': when_text,
               'state': f'state as of {when_text} (the last engine check); changes after it are lost except as reported '
                        'in lost and refs_changed_after',
               'history': history,
               'lost': lost, 'lost_refs': [f'refs/overlayfs-pipeline/lost/{name}/{c[:12]}' for c in lost],
               'refs_changed_after': moved,
               'unknown_after': f'commits, refs/worktree/* changes, HEAD moves and staged changes after {when_text} '
                                f'are recorded nowhere' + ('' if survived else ' (the admin directory left no reflog)') +
                                ' and cannot be reported',
               'lost_detection': 'commits this registration reached as the engine recorded them (HEAD, refs/worktree/*, '
                                 'HEAD reflog)' + (' and the surviving reflog' if survived else '') +
                                 ' that no ref or worktree HEAD reaches now',
               'index': 'rebuilt from HEAD: what was staged and not committed shows as unstaged'}
        m['restored'] = {k: rec[k] for k in ('engine_head', 'lost', 'branch_note', 'as_of')}
        m['restored']['at'] = datetime.datetime.now().isoformat(timespec='seconds')
        self.write_meta(name, m)
        self.try_sync(name, wt)
        self.audit('restore', **rec)
        return rec

    def rechain(self, name, m, wt):
        """Move the worktree onto a chain of the same commit over the newest
        base, so its old base can go (S4). Allowed only when nothing in its
        view changes: every path the chain serves (not in the upper) must be
        the same file, kind, mode and mtime in the new chain (with the blob
        store an unchanged file is the same object, the same inode); else the
        new chain is released and the worktree stays."""
        got = self.svc('rechain', name=name, base=m['base'])[0]
        if not got['changed']:
            return 'already on the newest base'
        upper = os.path.join(self.upper_dir(name), 'upper')
        served = lambda lowers: {p: v for p, v in merged_view([upper] + lowers).items()
                                 if not v[1].startswith(upper + '/')}
        old, new = served(m['lowers']), served(got['lowers'])

        def ident(full):
            st = os.lstat(full)
            if stat.S_ISLNK(st.st_mode):
                return ('l', os.readlink(full))  # tools follow a link; its own mtime is the layer's
            return (stat.S_IFMT(st.st_mode), stat.S_IMODE(st.st_mode), st.st_size, st.st_mtime_ns, st.st_ino)
        differ = sorted(p for p in set(old) | set(new)
                        if p not in old or p not in new or (old[p][0] != 'd' and ident(old[p][1]) != ident(new[p][1])))
        if differ:
            self.svc('unregister', name=name + '.rechain')
            self.audit('rechain-refused', name=name, differences=differ[:20])
            raise WtError(f'{wt}: the chain over the newest base would change {len(differ)} served paths '
                          f'(e.g. {differ[:3]}); it stays on its chain')
        before = self.snapshot(wt, self.git)
        self.detach_and_wait(wt)
        self.mount(wt, got['lowers'], self.upper_dir(name))
        after = self.snapshot(wt, self.git)
        bad = [k for k in before if before[k] != after[k]]
        if bad:
            self.detach_and_wait(wt)
            self.mount(wt, m['lowers'], self.upper_dir(name))
            self.svc('unregister', name=name + '.rechain')
            raise WtError(f'{wt}: git state differs on the new chain: {bad} '
                          f'(e.g. {bad[0]} before {before[bad[0]][:300]!r}, after {after[bad[0]][:300]!r}); '
                          'the old chain is mounted again')
        self.svc('switch', name=name)
        m.update(chain=got['chain'], lowers=got['lowers'])
        self.write_meta(name, m)
        self.audit('rechain', name=name, old_chain=got.get('old_chain'), chain=got['chain'])
        return f'rechained onto {got["chain"]} (was {got.get("old_chain")})'

    @holding_name_lock(60)
    def remount(self, name, rechain=False):
        """Serve a mounted worktree with the configured fuse-overlayfs (wt's
        remount): detach lazily, wait for the old daemon's exit, mount again over
        the same layers, and prove that git sees the same state."""
        m = self.meta(name)
        if m is None:
            raise WtError(f'no worktree {name}')
        wt = self.wt_path(name)
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; use worktree recover {name}')
        if self.registration(wt)[0] is None:
            raise WtError(f'{wt} has no git registration; worktree remove --discard {name}')
        held = self.holders_any_ns(wt)
        if held:
            raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
        if rechain:
            return self.rechain(name, m, wt)
        exe = self.fuse_selftest()
        pid = self.daemon_of(wt)
        old_exe = os.readlink(f'/proc/{pid}/exe') if pid else None
        if old_exe and os.path.realpath(old_exe) == os.path.realpath(exe):
            return f'already served by {exe}'
        before = self.snapshot(wt, self.git)
        self.detach_and_wait(wt)
        self.mount(wt, m['lowers'], self.upper_dir(name))
        after = self.snapshot(wt, self.git)
        bad = [k for k in before if before[k] != after[k]]
        self.audit('remount', name=name, old_daemon=old_exe, new_daemon=exe, differences=bad)
        if bad:
            raise WtError(f'{wt}: git state differs after remount: {bad} '
                          f'(upper untouched at {self.upper_dir(name)})')
        if not self.registration(wt)[1]:
            self.lock_worktree(wt)
        return f'remounted with {exe} (was {old_exe})'

    # -- import of overlay-worktree's worktrees ---------------------------
    def line_ancestor(self, line, pos, head, env):
        """The newest commit of the published first-parent LINE that is an
        ancestor of HEAD (binary search: along a first-parent line ancestry
        is monotonic), or None."""
        lo, hi = 0, len(line)  # line[0] is the tip
        while lo < hi:
            mid = (lo + hi) // 2
            if subprocess.run(['git', '-C', self.repo, 'merge-base', '--is-ancestor', line[mid], head],
                              env=env).returncode == 0:
                hi = mid
            else:
                lo = mid + 1
        return line[lo] if lo < len(line) else None

    def tree_bytes(self, oid, env):
        if oid not in self._tree_bytes:
            out = self.git('ls-tree', '-r', '-l', '-z', oid, env=env)
            total = 0
            for rec in out.split('\0'):
                if rec:
                    size = rec.split('\t', 1)[0].split()[3]
                    total += int(size) if size.isdigit() else 0
            self._tree_bytes[oid] = total
        return self._tree_bytes[oid]

    def plan(self, heads, tip, env, forced_base=None, legacy=None):
        """Choose a base per worktree on the published first-parent line (the
        only commits a chain grows along by deltas), minimising its committed
        difference (wt's cost) among the commit where it left the line and the
        8 line commits on each side; then price the lower layers the chosen
        bases need, the way `ensure` builds them, and the free space."""
        self._sizes, self._costs, self._tree_bytes = {}, {}, {}
        line = self.git('rev-list', '--first-parent', tip, env=env).split()
        pos = {o: i for i, o in enumerate(line)}
        if forced_base and forced_base not in pos:
            raise WtError(f'--base {forced_base[:12]} is not on the published first-parent line')
        out = {}
        for d, head in heads.items():
            if forced_base:
                cands = {forced_base}
            else:
                fork = self.line_ancestor(line, pos, head, env)
                cands = {tip}
                if fork:
                    i = pos[fork]
                    cands.update(line[max(0, i - 8):i + 9])
            best = min(cands, key=lambda b: (self.upper_cost(head, b, env), pos[b]))
            out[d] = {'base': best, 'head': head, 'est_committed_bytes': self.upper_cost(head, best, env)}
            # The new upper holds at most the committed difference plus what
            # the old upper holds (uncommitted work, files git rewrote, which
            # may stay for their mtime).
            name = legacy.name_of(d) if legacy else None
            out[d]['old_upper_bytes'] = dir_bytes(os.path.join(legacy.upper_dir(name), 'upper')) if name else 0
        # Lower layers, newest base first, as ensure builds them: the newest
        # needs a flat export unless chained; each older one a reverse delta
        # from the one after it (whose layers carry newer commit times), or a
        # flat export when the chain would pass 32 layers or 5% of its base.
        chained = self.existing_chains()
        bases = sorted({p['base'] for p in out.values()}, key=lambda b: pos[b])
        lower, cur = 0, None  # cur: (oid, depth, base bytes, delta bytes)
        for b in bases:
            if b in chained:
                cur = (b, chained[b][0], chained[b][1], chained[b][2])
                continue
            if cur is not None:
                d = self.upper_cost(b, cur[0], env)
                if cur[1] + 1 < MAX_DEPTH and cur[3] + d <= MAX_DELTA_FRACTION * cur[2]:
                    lower += d
                    cur = (b, cur[1] + 1, cur[2], cur[3] + d)
                    continue
            t = self.tree_bytes(b, env)
            lower += t
            cur = (b, 1, t, 0)
        # Layer file + unpacked upper, each at most committed + old upper.
        uppers = 2 * sum(p['est_committed_bytes'] + p['old_upper_bytes'] for p in out.values())
        free = self.free_bytes()
        need = lower + uppers
        return out, {'bases_in_order': bases, 'lower_bytes': lower, 'upper_bytes': uppers, 'need_bytes': need,
                     'free_bytes': free, 'shortfall_bytes': max(0, need - free)}

    def existing_chains(self):
        """oid -> (depth, base bytes, delta bytes) of the service's chains the
        caller can read (the layers directory is readable to its group)."""
        out = {}
        if self.standalone:
            return out
        root = self.info['layers']
        try:
            names = os.listdir(os.path.join(root, 'chains'))
        except OSError:
            return out
        for n in names:
            try:
                c = json.load(open(os.path.join(root, 'chains', n)))
                recs = [json.load(open(os.path.join(root, 'layers', l + '.json'))) for l in c['layers']]
            except (OSError, ValueError):
                continue
            out[c['oid']] = (len(recs), recs[0]['bytes'], sum(r['bytes'] for r in recs[1:]))
        return out

    def free_bytes(self):
        """Free bytes where new layers and uppers go (the smaller, if they are
        on different filesystems)."""
        test = os.environ.get('OVERLAYFS_PIPELINE_TEST_FREE_BYTES')
        if test:
            return int(test)
        paths = [self.uppers if not self.standalone else self.legacy_root]
        if not self.standalone:
            paths.append(self.info['layers'])
        free = []
        for p in paths:
            while not os.path.exists(p):
                p = os.path.dirname(p)
            st = os.statvfs(p)
            free.append(st.f_bavail * st.f_frsize)
        return min(free)

    def blob_sizes(self, shas, env):
        missing = [s for s in shas if s not in self._sizes]
        if missing:
            out = self.git('cat-file', '--batch-check=%(objectname) %(objectsize)',
                           input='\n'.join(missing) + '\n', env=env)
            for line in out.splitlines():
                sha, size = line.split()[:2]
                self._sizes[sha] = int(size) if size.isdigit() else 0
        return sum(self._sizes.get(s, 0) for s in shas)

    def upper_cost(self, head, base, env):
        """Bytes of HEAD's blobs that differ from BASE (uncommitted state excluded:
        it is the same for every base)."""
        key = (head, base)
        if key not in self._costs:
            out = self.git('diff-tree', '-r', '--no-renames', '-z', base, head, env=env)
            parts = out.split('\0')
            shas = []
            for i in range(0, len(parts) - 1, 2):
                meta = parts[i].split()
                if len(meta) >= 4 and meta[1] != '160000' and set(meta[3]) != {'0'}:
                    shas.append(meta[3])
            self._costs[key] = self.blob_sizes(shas, env)
        return self._costs[key]

    @staticmethod
    def snapshot(wt, git):
        """Everything import must preserve, as comparable values.  Read-only:
        GIT_OPTIONAL_LOCKS=0 keeps `git status` from refreshing the index."""
        env = dict(os.environ, GIT_OPTIONAL_LOCKS='0')

        def g(*a):
            return git(*a, cwd=wt, check=False, env=env)
        return {
            'head': g('rev-parse', 'HEAD').strip(),
            'symref': g('symbolic-ref', '-q', 'HEAD').strip(),
            'status': g('status', '--porcelain=v1', '-z', '--untracked-files=all', '--ignored=matching'),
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
    def xattrs_of(full):
        """Extended attributes of FULL (not followed), hex-encoded, without
        fuse-overlayfs' and overlayfs' own bookkeeping."""
        try:
            names = os.listxattr(full, follow_symlinks=False)
        except OSError:
            return ()
        out = []
        for n in sorted(names):
            if n.startswith(XATTR_PRIVATE):
                continue
            try:
                out.append((n, os.getxattr(full, n, follow_symlinks=False).hex()))
            except OSError:
                continue
        return tuple(out)

    @classmethod
    def manifest(cls, root, content=True):
        """path -> (type, mode, size, link target or device, sha1, xattrs,
        mtime_ns, hard-link group).  Types: f l d p (FIFO) c b s; only regular
        files are ever opened.  mtime_ns is None for directories (overlay
        changes them when it copies up).  The hard-link group is the first path
        (in sorted walk order) of the same inode, for files with nlink > 1."""
        out, inodes = {}, {}
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames.sort()
            rel = os.path.relpath(dirpath, root)
            for n in sorted(dirnames + filenames):
                full = os.path.join(dirpath, n)
                p = n if rel == '.' else f'{rel}/{n}'
                st = os.lstat(full)
                xa = cls.xattrs_of(full)
                m = st.st_mode
                if stat.S_ISLNK(m):
                    out[p] = ('l', 0, 0, os.readlink(full), '', xa, st.st_mtime_ns, '')
                elif stat.S_ISDIR(m):
                    out[p] = ('d', m & 0o7777, 0, '', '', xa, None, '')
                elif stat.S_ISREG(m):
                    h = ''
                    if content:
                        sha = hashlib.sha1()
                        with open(full, 'rb') as f:
                            for chunk in iter(lambda: f.read(1 << 20), b''):
                                sha.update(chunk)
                        h = sha.hexdigest()
                    inodes.setdefault((st.st_dev, st.st_ino), []).append(p)
                    out[p] = ('f', m & 0o7777, st.st_size, '', h, xa, st.st_mtime_ns, (st.st_dev, st.st_ino))
                else:
                    kind = 'p' if stat.S_ISFIFO(m) else 'c' if stat.S_ISCHR(m) else 'b' if stat.S_ISBLK(m) else 's'
                    out[p] = (kind, m & 0o7777, 0, str(st.st_rdev), '', xa, st.st_mtime_ns, '')
        # Hard links by inode number: fuse-overlayfs reports st_nlink
        # inconsistently for the names of one upper inode (measured: 2 and 1).
        for p, v in out.items():
            if v[0] == 'f':
                names = inodes[v[7]]
                out[p] = v[:7] + (min(names) if len(names) > 1 else '',)
        return out

    @staticmethod
    def compare_views(ref, new, upper_served):
        """Differences between two manifests: everything must be equal, except
        that an entry the chain serves (not in UPPER_SERVED) carries its
        layer's mtime, which may only be newer than the reference's: a build
        compares sources with its outputs by age, so a newer source at worst
        rebuilds, an older one would leave stale outputs (nprobe_mtime_make)."""
        bad = []
        for p in sorted(set(ref) | set(new)):
            a, b = ref.get(p), new.get(p)
            if a is None or b is None:
                bad.append((p, a and a[0], b and b[0]))
                continue
            # Hard-link groups matter where the upper holds the file: files
            # the chain serves share inodes whenever their content and mode
            # are equal (the blob store), which is no link of the worktree's.
            # (Needed although mounts hide the store's links: unimport reads
            # the upper directly; without it review2_unimport fails.)
            if a[:6] != b[:6] or (p in upper_served and a[7] != b[7]):
                bad.append((p, a[:6] + (a[7],), b[:6] + (b[7],)))
            elif a[0] != 'd' and (b[6] != a[6] if p in upper_served else b[6] < a[6]):
                bad.append((p, 'mtime', a[6], b[6]))
        return bad

    @staticmethod
    def upper_served(upper):
        """Paths of the non-directory entries an upper layer itself holds."""
        out = set()
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            for n in filenames + [d for d in dirnames if os.path.islink(os.path.join(dirpath, d))]:
                if not n.startswith('.wh.'):
                    out.add(n if rel == '.' else f'{rel}/{n}')
        return out

    @classmethod
    def fingerprint(cls, upper):
        """Every entry of an old upper layer with what any write changes
        (size, mtime, ctime, mode, device, xattrs): equal fingerprints mean the
        upper was not written in between."""
        out = {}
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            for n in ['.'] if rel == '.' else []:
                st = os.lstat(dirpath)
                out['.'] = (st.st_mode, st.st_size, st.st_mtime_ns, st.st_ctime_ns)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                out[n if rel == '.' else f'{rel}/{n}'] = (st.st_mode, st.st_size, st.st_mtime_ns, st.st_ctime_ns,
                                                         st.st_rdev, cls.xattrs_of(full))
        return out

    @staticmethod
    def touched_paths(upper):
        """Paths an old upper layer changes (entries and whiteouts) and the
        directories it makes opaque; everything else in the view is the old
        lower's, unchanged."""
        touched, opaque = set(), set()
        for dirpath, dirnames, filenames in os.walk(upper):
            rel = os.path.relpath(dirpath, upper)
            rel = '' if rel == '.' else rel
            try:
                xattrs = os.listxattr(dirpath, follow_symlinks=False)
            except OSError:
                xattrs = []
            if rel and (OPAQUE in filenames or any(x.endswith('opaque') for x in xattrs)):
                opaque.add(rel)
            for n in dirnames + filenames:
                if n == OPAQUE:
                    continue
                name = n[4:] if n.startswith('.wh.') else n
                touched.add(f'{rel}/{name}' if rel else name)
        return touched, opaque

    def stage(self, wt, old_upper, old_index, new_index, mtimes):
        """The upper layer that turns the new base's chain into the view of WT:
        ops ('dir'|'file'|'tree'|'wh', path) and their file bytes, without
        writing anything.  A path the old upper does not touch is the old base's
        blob (wt verified its lower against `git ls-tree`), so only touched
        regular files are read and hashed; nothing else is ever opened."""
        old_entries, _ = old_index
        new_entries, new_dirs = new_index
        new_gitlinks = {p for p, (m, _) in new_entries.items() if m == '160000'}
        touched, opaque = self.touched_paths(old_upper) if old_upper else (None, set())

        def is_touched(p):
            if touched is None or p in touched:
                return True
            parts = p.split('/')
            return any('/'.join(parts[:i]) in opaque for i in range(1, len(parts) + 1))

        # The view of WT: kind, mode, blob id (hashed for touched files), size,
        # whether it must come from the upper whatever its content.
        view, to_hash, inodes = {}, [], {}
        for dirpath, dirnames, filenames in os.walk(wt):
            rel = os.path.relpath(dirpath, wt)
            for n in dirnames + filenames:
                p = n if rel == '.' else f'{rel}/{n}'
                if n.startswith('.wh.'):
                    raise WtError(f'{wt}/{p} is named like a whiteout, which overlay would hide; refusing')
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                # Extended attributes, hard links and pre-layer mtimes exist
                # only in the upper: such an entry is copied whatever its content.
                pinned = bool(self.xattrs_of(full))
                if stat.S_ISDIR(st.st_mode):
                    view[p] = ['d', st.st_mode & 0o7777, None, 0, pinned, None]
                    continue
                if stat.S_ISSOCK(st.st_mode) or stat.S_ISCHR(st.st_mode) or stat.S_ISBLK(st.st_mode):
                    raise WtError(f'{wt}/{p} is a socket or device node, which a layer file cannot carry '
                                  'for an unprivileged user; remove it first')
                if stat.S_ISFIFO(st.st_mode):
                    view[p] = ['p', st.st_mode & 0o7777, None, 0, True, None]
                    continue
                kind = 'l' if stat.S_ISLNK(st.st_mode) else 'f'
                if kind == 'f':
                    inodes.setdefault((st.st_dev, st.st_ino), []).append(p)
                ident = None
                if not is_touched(p) and p in old_entries:
                    m, o = old_entries[p]
                    if (m == '120000') == (kind == 'l') and m != '160000':
                        ident = o
                if ident is None:
                    if kind == 'l':
                        ident = hash_link(os.readlink(full), self.repo)
                    else:
                        to_hash.append(p)
                view[p] = [kind, st.st_mode & 0o7777, ident, 0 if kind == 'l' else st.st_size, pinned, st.st_mtime_ns]
        for p, h in zip(to_hash, hash_paths([os.path.join(wt, p) for p in to_hash], self.repo)):
            view[p][2] = h
        for names in inodes.values():  # hard links exist only in an upper
            if len(names) > 1:
                for p in names:
                    view[p][4] = True

        def lower_kind(p):
            if p in new_dirs or p in new_gitlinks:
                return 'd'
            if p in new_entries:
                return 'l' if new_entries[p][0] == '120000' else 'f'
            return None

        def lower_mode(p):
            if lower_kind(p) == 'd':
                return 0o755
            return 0o755 if new_entries[p][0] == '100755' else 0o644

        children = {}
        for p in list(view) + list(new_entries) + list(new_dirs):
            children.setdefault(p.rsplit('/', 1)[0] if '/' in p else '', set()).add(p)
        ops, nbytes = [], 0
        stats = {'pinned_mtime': 0, 'pinned_mtime_bytes': 0}

        def walk(d):
            nonlocal nbytes
            for p in sorted(children.get(d, ())):
                v, lk = view.get(p), lower_kind(p)
                if v is None:
                    if lk is not None:
                        if self.fault == 'skip-whiteout' and not any(o[0] == 'skipped' for o in ops):
                            ops.append(('skipped', p))
                            continue
                        ops.append(('wh', p))
                    continue
                if self.fault == 'drop-untracked' and p.endswith('untracked_probe.txt'):
                    continue
                if v[0] == 'd':
                    if lk == 'd':
                        if v[1] != lower_mode(p) or v[4]:
                            ops.append(('dir', p))
                        walk(p)
                    else:
                        ops.append(('tree', p))
                        nbytes += sum(x[3] for q, x in view.items() if q.startswith(p + '/'))
                    continue
                same = lk == v[0] and new_entries[p][1] == v[2] and (v[0] == 'l' or v[1] == lower_mode(p))
                if same and not v[4] and mtimes[p] < v[5]:
                    # The chain would serve it older than the view has it: a
                    # build would take its outputs as newer than this source.
                    stats['pinned_mtime'] += 1
                    stats['pinned_mtime_bytes'] += v[3]
                    same = False
                if v[4] or not same:
                    ops.append(('file', p))
                    nbytes += v[3]
        walk('')
        return [o for o in ops if o[0] != 'skipped'], nbytes, stats

    def tar_add(self, tar, full, arcname):
        """One entry, with its xattrs and its exact mtime in PAX records
        (SCHILY.xattr.* as GNU tar writes them, OVP.mtime_ns for nanoseconds);
        regular files are the only ones opened."""
        info = tar.gettarinfo(full, arcname)
        for n, v in self.xattrs_of(full):
            info.pax_headers['SCHILY.xattr.' + n] = bytes.fromhex(v).decode('utf-8', 'surrogateescape')
        info.pax_headers['OVP.mtime_ns'] = str(os.lstat(full).st_mtime_ns)
        if info.isreg():
            with open(full, 'rb') as f:
                tar.addfile(info, f)
        else:
            tar.addfile(info)

    def write_layer(self, wt, ops, path):
        """The layer file: a tar of the new upper (every ancestor directory
        with WT's mode, `.wh.<name>` files for whiteouts, xattrs, mtimes, hard
        links, FIFOs)."""
        dirs = set()
        for _, p in ops:
            parts = p.split('/')
            dirs.update('/'.join(parts[:i]) for i in range(1, len(parts)))
        with tarfile.open(path + '.tmp', 'w', format=tarfile.PAX_FORMAT, encoding='utf-8',
                          errors='surrogateescape') as tar:
            for d in sorted(dirs):
                self.tar_add(tar, os.path.join(wt, d), d)
            for op, p in ops:
                if op == 'wh':
                    info = tarfile.TarInfo(os.path.join(os.path.dirname(p), '.wh.' + os.path.basename(p)))
                    info.mode = 0o644
                    tar.addfile(info)
                    continue
                self.tar_add(tar, os.path.join(wt, p), p)
                if op == 'tree':
                    for dirpath, dirnames, filenames in os.walk(os.path.join(wt, p)):
                        dirnames.sort()
                        for n in sorted(dirnames + filenames):
                            full = os.path.join(dirpath, n)
                            self.tar_add(tar, full, os.path.relpath(full, wt))
        with open(path + '.tmp', 'rb') as f:
            os.fsync(f.fileno())
        os.rename(path + '.tmp', path)

    @staticmethod
    def extract_layer(path, dest):
        """Unpack a layer file into an upper, then apply its xattrs and mtimes."""
        with tarfile.open(path, encoding='utf-8', errors='surrogateescape') as tar:
            members = tar.getmembers()
            tar.extractall(dest, filter='fully_trusted')
        for m in members:
            full = os.path.join(dest, m.name)
            for k, v in m.pax_headers.items():
                if k.startswith('SCHILY.xattr.'):
                    os.setxattr(full, k[len('SCHILY.xattr.'):], v.encode('utf-8', 'surrogateescape'),
                                follow_symlinks=False)
        for m in members:
            ns = m.pax_headers.get('OVP.mtime_ns')
            if ns and not m.isdir():
                os.utime(os.path.join(dest, m.name), ns=(int(ns), int(ns)), follow_symlinks=False)

    # -- the import transaction ------------------------------------------
    def name_lock(self, name, wait=0):
        """The per-worktree lock every state transition holds (create, remove,
        recover, remount, reaper removals, the mount watcher, import,
        unimport). Reentrant within this process. WAIT seconds for it, then
        refused (exit 75); the returned value goes to name_unlock."""
        if not NAME_RE.match(name):
            raise WtError(f'bad name {name!r}: use [A-Za-z0-9._-], at most 64 characters')
        if name in self._held:
            self._held[name][1] += 1
            return name
        self.ensure_uppers()
        fd = os.open(os.path.join(self.uppers, f'.{name}.lock'), os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + wait
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    raise Refusal(f'another operation on worktree {name} is running (its lock is held)')
                time.sleep(0.1)
        self._held[name] = [fd, 1]
        return name

    def name_unlock(self, name):
        held = self._held.get(name)
        if not held:
            return
        held[1] -= 1
        if held[1] == 0:
            del self._held[name]
            os.close(held[0])

    def reaper_lock(self, wait=50):
        """One reaper at a time per user and project: the mount watcher and the
        full reaper never run concurrently. Waited for at most WAIT seconds
        (less than the watcher's period): a pass that cannot have it is
        skipped, naming the holder, instead of queueing behind a hung one."""
        self.ensure_uppers()
        path = os.path.join(self.uppers, '.reaper.lock')
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        deadline = time.monotonic() + float(os.environ.get('WT_REAPER_LOCK_WAIT', wait))
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return fd
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    os.close(fd)
                    holders = lock_holders(path)
                    self.audit('reaper-skipped', held_by=holders)
                    raise Refusal(f'another reaper pass holds {path} (pids {holders}); this pass is skipped')
                time.sleep(0.2)

    def journal_path(self, name):
        return os.path.join(self.upper_dir(name) + '.import', 'journal.json')

    def journal(self, name):
        p = self.journal_path(name)
        if not os.path.exists(p):
            return None
        with open(p) as f:
            return json.load(f)

    def phase(self, j, phase):
        """Record the import's phase on disk before acting on it; recovery
        reads it after a crash at any step."""
        j['phase'] = phase
        j.setdefault('history', []).append([phase, datetime.datetime.now().isoformat(timespec='seconds')])
        write_json(self.journal_path(j['name']), j)
        self.audit('import-phase', name=j['name'], phase=phase)
        if os.environ.get('WT_TEST_KILL_AT') == phase:
            os.kill(os.getpid(), 9)

    def legacy_daemons(self, j):
        """pids of fuse-overlayfs processes still serving the old upper."""
        needle = j['old_upper'].encode()
        out = []
        for pid in filter(str.isdigit, os.listdir('/proc')):
            try:
                cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
            except OSError:
                continue
            if cmd.startswith(b'fuse-overlayfs') or b'/fuse-overlayfs' in cmd.split(b'\0')[0]:
                if needle + b',' in cmd or needle + b'\0' in cmd:
                    out.append(int(pid))
        return out

    @staticmethod
    def tree_listing(root):
        """(path, kind, size or link target) of every entry under ROOT."""
        out = set()
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for n in dirnames + filenames:
                full = os.path.join(dirpath, n)
                st = os.lstat(full)
                p = n if rel == '.' else f'{rel}/{n}'
                out.add((p, 'l', os.readlink(full)) if stat.S_ISLNK(st.st_mode) else
                        (p, 'd', 0) if stat.S_ISDIR(st.st_mode) else (p, 'f', st.st_size))
        return out

    def mount_legacy(self, j, at):
        """The old stack: its lower, the old upper and work.  The original
        lower is used only when it is complete: wt's completion marker exists
        and it holds exactly what the hard-linked copy kept at commit holds (an
        interrupted `wt gc` deletes part of it first).  When the old tool's gc
        deleted it, the copy goes back to its place (with the marker); when it
        is incomplete, the copy is mounted directly."""
        lower, kept = j['old_lower'], j.get('old_lower_kept')
        have_kept = bool(kept) and os.path.isdir(kept)
        if not os.path.isdir(lower) and have_kept:
            os.rename(kept, lower)
            if not os.path.exists(lower + '.complete'):
                write_json(lower + '.complete', {'oid': os.path.basename(lower), 'restored_by': 'worktree unimport'})
        elif have_kept and (not os.path.exists(lower + '.complete') or
                            self.tree_listing(lower) != self.tree_listing(kept)):
            print(f'worktree: the old lower {lower} is incomplete; mounting the copy kept at {kept}', file=sys.stderr)
            self.audit('legacy-lower-incomplete', name=j['name'], lower=lower, kept=kept)
            lower = kept
        if not os.path.isdir(lower):
            raise WtError(f'the old lower {lower} is gone (and no copy was kept); the legacy stack cannot be mounted')
        # The fork, with .git protected, as every worktree mount (the old tool's
        # binary may ignore protect=; unknown options would fail on the fork).
        run_fuse(self.fuse_selftest(), [lower], j['old_upper'], j['old_work'], at,
                 os.path.join(os.path.dirname(j['old_upper']), 'fuse.log'), protect=['.git'])

    def mount_frozen(self, j, at):
        """The old stack, read-only (no upper): what the worktree held when its
        daemon exited."""
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [j['old_upper'], j['old_lower']], None, None, at,
                 os.path.join(self.upper_dir(j['name']) + '.import', 'frozen.log'), threads=FUSE_THREADS)

    def state_of(self, wt):
        """What is mounted at WT, from mountinfo and the serving daemon."""
        state = self.mount_state(wt)
        pid = self.daemon_of(wt) if state != 'absent' else None
        return f'{state}' + (f' (daemon {pid})' if pid else '')

    def serving(self, wt, upper_dir):
        """True when the daemon mounted at WT serves UPPER_DIR's upper."""
        pid = self.daemon_of(wt) if self.mount_state(wt) != 'absent' else None
        if not pid:
            return False
        try:
            cmd = open(f'/proc/{pid}/cmdline', 'rb').read()
        except OSError:
            return False
        return f'upperdir={upper_dir}/upper,'.encode() in cmd

    def clear_mountpoint(self, j, wt, into_upper=None):
        """Entries written under the bare mountpoint while nothing was mounted
        (by absolute path) would be hidden by the next mount: move them into
        INTO_UPPER where their name is free, else beside the uppers, and say so."""
        os.makedirs(wt, exist_ok=True)
        stray = os.listdir(wt)
        if not stray:
            return []
        keep = os.path.join(self.uppers, f'{j["name"]}.stray-{datetime.datetime.now():%Y%m%d-%H%M%S}')
        moved = []
        for n in stray:
            src = os.path.join(wt, n)
            if into_upper and not os.path.lexists(os.path.join(into_upper, n)):
                shutil.move(src, os.path.join(into_upper, n))
                moved.append(f'{n} -> the worktree')
            else:
                os.makedirs(keep, mode=0o700, exist_ok=True)
                shutil.move(src, os.path.join(keep, n))
                moved.append(f'{n} -> {keep}')
        print(f'worktree: {wt} held {len(stray)} entries written while it was unmounted: {moved}', file=sys.stderr)
        self.audit('stray-entries', name=j['name'], moved=moved)
        j.setdefault('stray', []).extend(moved)
        return moved

    def rollback(self, j, reason):
        """Undo an import that has not reached 'mounted' (before that the new
        upper was never exposed at the worktree path, so nobody wrote it):
        the old stack back at the path, the new upper deleted, unregistered.
        Refuses (exit 75), changing nothing, while an old daemon still serves
        the old upper somewhere: a dying fuse daemon unmounts its path, so a
        mount made before it is gone would be torn down."""
        wt, name = j['worktree'], j['name']
        if j['phase'] in ('mounted', 'committed'):
            raise WtError(f'{name}: the import reached {j["phase"]}; it is never rolled back from there')
        if j['phase'] not in ('preparing', 'staged'):
            alive = self.legacy_daemons(j)
            if alive and self.mount_state(wt) != 'mounted':
                raise Refusal(f'{wt} is NOT mounted ({self.state_of(wt)}); the old daemon {alive} still serves '
                              f'copies in the mount namespaces of pids {self.copies_elsewhere(wt)}; the old upper '
                              f'{j["old_upper"]} is intact; run `worktree recover {name}` once they are gone')
            if self.mount_state(wt) == 'absent':
                self.clear_mountpoint(j, wt)
                self.mount_legacy(j, wt)
        for d in ('.verify', '.frozen', '.final'):
            mp = self.upper_dir(name) + d
            if self.mount_state(mp) != 'absent':
                self.detach_and_wait(mp)
            if os.path.isdir(mp) and not os.listdir(mp):
                os.rmdir(mp)
        shutil.rmtree(self.upper_dir(name), ignore_errors=True)
        self.svc('unregister', name=name)
        j['error'] = str(reason)
        self.phase(j, 'rolled-back')

    def keep_old_lower(self, j):
        """A hard-linked copy of the old lower beside the import (no data is
        copied): the old tool's gc deletes a lower no meta.json names, and
        unimport needs it until the import is confirmed."""
        dst = os.path.join(self.upper_dir(j['name']) + '.import', 'old-lower')
        if os.path.isdir(dst):
            return dst
        src = j['old_lower']
        tmp = dst + '.tmp'
        shutil.rmtree(tmp, ignore_errors=True)
        try:
            link_tree(src, tmp)
        except OSError as e:
            shutil.rmtree(tmp, ignore_errors=True)
            raise WtError(f'cannot keep a hard-linked copy of the old lower {src} in {tmp} ({e}); '
                          'the uppers must be on the old lowers\' filesystem') from None
        os.rename(tmp, dst)
        return dst

    def commit(self, j):
        """The import's last step, idempotent (recovery repeats it): the old
        lower is kept, the old tool stops managing the worktree, the new meta
        takes over."""
        j['old_lower_kept'] = self.keep_old_lower(j)
        write_json(self.journal_path(j['name']), j)
        legacy_meta = os.path.join(os.path.dirname(j['old_upper']), 'meta.json')
        if os.path.exists(legacy_meta):
            os.rename(legacy_meta, os.path.join(os.path.dirname(j['old_upper']), 'meta.imported.json'))
        self.write_meta(j['name'], {'name': j['name'], 'project': self.project, 'base': j['base'],
                                    'chain': j['chain'], 'lowers': j['lowers'], 'worktree': j['worktree'],
                                    'repo': self.repo, 'created': j.get('created'), 'imported': j['started'],
                                    'imported_from': os.path.dirname(j['old_upper']),
                                    'layer_file': j['layer_file']})
        self.phase(j, 'committed')

    def expose(self, j):
        """Mount the verified new stack at the worktree path (phase 'mounted'
        is on disk before this), then commit."""
        wt, upper_dir = j['worktree'], self.upper_dir(j['name'])
        if not self.serving(wt, upper_dir):
            if self.mount_state(wt) != 'absent':
                raise WtError(f'{wt} is mounted by something else ({self.state_of(wt)}); the verified import '
                              f'waits in {upper_dir}: `worktree recover {j["name"]}` once it is gone')
            self.clear_mountpoint(j, wt, into_upper=os.path.join(upper_dir, 'upper'))
            self.mount(wt, j['lowers'], upper_dir)
        self.commit(j)

    def import_one(self, legacy, wt, base, env, dry_run, detach_timeout=300):
        """Take over the overlay-worktree worktree WT at the same path.

        Safe by construction, not by timing: (1) stage the new upper from the
        live view, write it as a layer file, verify it on a separate mount;
        (2) detach the old mount and wait for its daemon's exit -- after that
        nothing can write the old upper; (3) compare the old upper with its
        fingerprint taken before staging, and restage from a read-only mount of
        the frozen old stack if anything changed; (4) verify the new stack on a
        private mountpoint against the frozen one (manifest with xattrs,
        mtimes and hard links; git state); (5) journal 'mounted' and only then
        expose it at the worktree path.  Every phase is journaled first;
        `worktree recover NAME` rolls back before 'mounted' and forward from
        it, so a new upper that may hold an agent's writes is never deleted.
        The old upper is never written; it stays, with a hard-linked copy of the
        old lower, until `worktree import --confirm`."""
        name = legacy.name_of(wt)
        rec = {'worktree': wt, 'name': name, 'base': base}
        if not name:
            raise WtError(f'{wt} is not <worktree_root>/{legacy.worktree_name} of the wt config')
        old = legacy.meta(name)
        if old is None:
            raise WtError(f'{wt}: no wt meta.json under {legacy.upper_dir(name)}')
        old_upper = os.path.join(legacy.upper_dir(name), 'upper')
        if self.mount_state(wt) != 'mounted':
            raise WtError(f'{wt} is not mounted; `wt recover {name}` first')
        if dry_run:
            ops, nbytes, pinned = self.stage(wt, old_upper, tree_index(legacy.repo, old['base']),
                                             tree_index(self.repo, base, env=env), self.layer_mtimes(base, env))
            rec.update(upper_entries=len(ops), est_layer_bytes=nbytes, old_base=old['base'],
                       whiteouts=sum(1 for o in ops if o[0] == 'wh'), **pinned)
            return rec
        if self.wt_path(name) != wt:
            raise WtError(f'{wt}: the project names this worktree {self.wt_path(name)}; '
                          'worktree.root and worktree.name must give the same path')
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j and j['phase'] not in ('rolled-back', 'unimported'):
                raise WtError(f'{wt}: an import is recorded in phase {j["phase"]}; '
                              f'`worktree recover {name}` (or `worktree unimport {name}`) first')
            return self.import_txn(legacy, name, wt, old, old_upper, base, env, rec, detach_timeout)
        finally:
            self.name_unlock(lock)

    def layer_mtimes(self, base, env, chain=None):
        """path -> the mtime (ns) the chain serves it with: exact from the
        chain's layers when it exists, else the base commit's committer time
        (every layer of a chain of BASE is stamped with its own commit's time,
        and the planner builds the flat base at the newest base, so none of
        BASE's layers is older)."""
        if chain is not None:
            view = merged_view(chain['lowers'])
            return {p: os.lstat(full).st_mtime_ns for p, (kind, full) in view.items() if kind != 'd'}
        t = int(self.git('show', '-s', '--format=%ct', base, env=env).strip()) * 10**9
        return collections.defaultdict(lambda: t)

    def import_txn(self, legacy, name, wt, old, old_upper, base, env, rec, detach_timeout):
        t0 = datetime.datetime.now()
        upper_dir = self.upper_dir(name)
        staging = upper_dir + '.import'
        if os.path.exists(upper_dir):
            raise WtError(f'{upper_dir} exists; a previous import or worktree owns it')
        shutil.rmtree(staging, ignore_errors=True)
        os.makedirs(staging)
        layer_file = os.path.join(staging, 'layer.tar')
        j = {'name': name, 'worktree': wt, 'base': base, 'started': t0.isoformat(timespec='seconds'),
             'created': old.get('created'), 'old_upper': old_upper, 'old_lower': old['lower'],
             'old_work': os.path.join(legacy.upper_dir(name), 'work'),
             'old_fuse': shutil.which(legacy.fuse_overlayfs) or legacy.fuse_overlayfs,
             'layer_file': layer_file}
        self.phase(j, 'preparing')
        timing = {}

        def lap(what, since=[time.monotonic()]):
            now = time.monotonic()
            timing[what] = round(now - since[0], 2)
            since[0] = now
        try:
            chain = self.svc('ensure', base=base, name=name)[0]
            j.update(chain=chain['chain'], lowers=chain['lowers'])
            new_index = tree_index(self.repo, base, env=env)
            old_index = tree_index(legacy.repo, old['base'])
            mtimes = self.layer_mtimes(base, env, chain)
            lap('ensure')
            # (1) Stage from the live view and verify it on its own mount.
            # Content is hashed only for the decisive comparison (the frozen
            # old stack against the new stack on its private mount); the early
            # checks compare everything else (measured: each full hash of an
            # 26k-file view costs about 10 s).
            fp0 = self.fingerprint(old_upper)
            view0 = self.manifest(wt, content=False)
            lap('manifest_live')
            ops, pinned = self.stage_and_verify(j, wt, old_upper, old_index, new_index, view0, mtimes)
            rec.update(upper_entries=len(ops), old_base=old['base'], whiteouts=sum(1 for o in ops if o[0] == 'wh'),
                       **pinned)
            lap('stage_verify')
            self.phase(j, 'staged')
            # (2) Freeze: no process may hold the worktree (liveness only: a
            # holder the scan cannot see changes nothing below); the
            # registration is locked; detach and wait for the old daemon.
            held = self.holders_any_ns(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            self.phase(j, 'detaching')
            self.detach_and_wait(wt, timeout=detach_timeout, journaled=j)
            self.phase(j, 'frozen')
            lap('detach')
            if self.fault == 'fail-after-detach':
                raise WtError('injected fault after the old mount was detached')
            # (3) The frozen old stack is the reference; restage if the old
            # upper changed after staging began.
            frozen = upper_dir + '.frozen'
            self.mount_frozen(j, frozen)
            try:
                ref = self.manifest(frozen)
                ref_git = self.snapshot(frozen, self.git)
                restaged = self.fingerprint(old_upper) != fp0 or strip_content(ref) != view0
                if restaged:
                    shutil.rmtree(upper_dir)
                    ops, pinned = self.stage_and_verify(j, frozen, old_upper, old_index, new_index,
                                                        strip_content(ref), mtimes)
            finally:
                self.detach_and_wait(frozen)
                os.rmdir(frozen)
            write_json(os.path.join(staging, 'manifest.json'), {p: list(v) for p, v in ref.items()})
            write_json(os.path.join(staging, 'git.json'), ref_git)
            rec['restaged'] = restaged
            lap('frozen_reference')
            # (4) The new stack on a private mountpoint, compared with the
            # frozen one: nobody can write it there.
            final = upper_dir + '.final'
            os.makedirs(final, exist_ok=True)
            self.mount(final, chain['lowers'], upper_dir)
            try:
                after = self.snapshot(final, self.git)
                bad = [k for k in ref_git if k != 'git_dir' and ref_git[k] != after[k]]
                if bad:
                    raise WtError(f'git state differs on the new stack: {bad}')
                diff = self.compare_views(ref, self.manifest(final),
                                          self.upper_served(os.path.join(upper_dir, 'upper')))
                if diff:
                    raise WtError(f'the new stack differs from the frozen one: {diff[:3]}')
            finally:
                self.detach_and_wait(final)
                os.rmdir(final)
            lap('final_verify')
            # (5) From here the import only goes forward.
            self.phase(j, 'mounted')
        except Exception as e:
            if os.environ.get('WT_TEST_KILL_AT'):
                raise
            try:
                self.rollback(j, e)
            except Refusal as stuck:
                raise Refusal(f'import of {wt} failed ({e}); {stuck}') from None
            raise (Refusal if isinstance(e, Refusal) else WtError)(
                f'import of {wt} rolled back, old mount in place ({self.state_of(wt)}): {e}') from None
        try:
            self.expose(j)
        except Exception as e:
            raise WtError(f'import of {wt} is verified but not exposed: {e}; the new upper is kept in '
                          f'{upper_dir}; `worktree recover {name}` finishes it') from None
        lap('expose_commit')
        rec.update(layer_file=layer_file, layer_file_bytes=os.path.getsize(layer_file),
                   upper_bytes=dir_bytes(os.path.join(upper_dir, 'upper')), chain=j['chain'], verify='ok',
                   stray=j.get('stray', []), timing=timing,
                   seconds=round((datetime.datetime.now() - t0).total_seconds(), 1))
        self.audit('import', **rec)
        return rec

    def stage_and_verify(self, j, view_root, old_upper, old_index, new_index, view_manifest, mtimes):
        """Write the layer file from VIEW_ROOT, unpack it into a fresh upper and
        check the new stack on its own mountpoint against VIEW_MANIFEST."""
        upper_dir = self.upper_dir(j['name'])
        ops, _, pinned = self.stage(view_root, old_upper, old_index, new_index, mtimes)
        self.write_layer(view_root, ops, j['layer_file'])
        os.makedirs(os.path.join(upper_dir, 'work'))
        os.makedirs(os.path.join(upper_dir, 'upper'))
        upper = os.path.join(upper_dir, 'upper')
        self.extract_layer(j['layer_file'], upper)
        os.chmod(upper, os.lstat(view_root).st_mode & 0o7777)
        tmp = upper_dir + '.verify'
        os.makedirs(tmp, exist_ok=True)
        self.mount(tmp, j['lowers'], upper_dir)
        try:
            diff = self.compare_views(view_manifest, self.manifest(tmp, content=False), self.upper_served(upper))
        finally:
            self.detach_and_wait(tmp)
            os.rmdir(tmp)
        if diff:
            raise WtError(f'new view differs from {view_root}: {diff[:3]}')
        return ops, pinned

    def recover_import(self, name):
        """Finish or undo an import or unimport a crash left in the middle,
        from its journal."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] in ('committed', 'rolled-back', 'unimported'):
                return None
            was = j['phase']
            if was == 'mounted':
                self.expose(j)  # verified before it was exposed: forward
                return f'import committed (was mounted); {j["worktree"]}: {self.state_of(j["worktree"])}'
            if was.startswith('unimport'):
                return self.recover_unimport(j)
            self.rollback(j, f'recovered from phase {was}')
            return f'import rolled back (was {was}); {j["worktree"]}: {self.state_of(j["worktree"])}'
        finally:
            self.name_unlock(lock)

    def new_upper_changed(self, j):
        """How the new stack's view differs from the one the import verified,
        read from the new upper on disk through a read-only mount (the new
        mount must be gone, so the upper is frozen)."""
        staging = self.upper_dir(j['name']) + '.import'
        ref = {p: tuple(tuple(map(tuple, x)) if i == 5 else x for i, x in enumerate(v))
               for p, v in json.load(open(os.path.join(staging, 'manifest.json'))).items()}
        upper = os.path.join(self.upper_dir(j['name']), 'upper')
        at = self.upper_dir(j['name']) + '.frozen'
        os.makedirs(at, exist_ok=True)
        run_fuse(self.fuse_selftest(), [upper] + j['lowers'], None, None, at, os.path.join(staging, 'frozen.log'),
                 threads=FUSE_THREADS)
        try:
            return self.compare_views(ref, self.manifest(at), self.upper_served(upper))
        finally:
            self.detach_and_wait(at)
            os.rmdir(at)

    def unimport(self, name, discard_new=False, detach_timeout=300):
        """Put the legacy stack (old lower + untouched old upper) back at the
        worktree path.  Decided on the frozen new upper: the new mount is
        detached and its daemon gone before the new upper is compared with its
        state at the import; a change refuses (the new stack is mounted again)
        unless DISCARD_NEW.  The new upper is kept beside the uppers, never
        deleted.  Journaled; `worktree recover NAME` finishes or abandons it."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed':
                raise WtError(f'{name}: no committed import to undo (phase {j and j["phase"]})')
            if j.get('confirmed'):
                raise WtError(f'{name}: the import was confirmed; the old layers may be gone')
            wt = j['worktree']
            held = self.holders_any_ns(wt)
            if held:
                raise Refusal(f'{wt} is in use by {", ".join(held)}; stop it first')
            if not self.registration(wt)[1]:
                self.lock_worktree(wt)
            j['unimport_discard_new'] = discard_new
            self.phase(j, 'unimporting')
            if self.mount_state(wt) != 'absent':
                self.detach_and_wait(wt, timeout=detach_timeout)
            self.phase(j, 'unimport-frozen')
            return self.unimport_finish(j)
        finally:
            self.name_unlock(lock)

    def unimport_finish(self, j):
        wt, name, upper_dir = j['worktree'], j['name'], self.upper_dir(j['name'])
        changed = self.new_upper_changed(j)
        if changed and not j.get('unimport_discard_new'):
            # Keep the agent's work: the new stack goes back.
            self.clear_mountpoint(j, wt, into_upper=os.path.join(upper_dir, 'upper'))
            self.mount(wt, j['lowers'], upper_dir)
            self.phase(j, 'committed')
            raise WtError(f'{wt} changed since the import ({len(changed)} entries of its upper, e.g. {changed[:3]}); '
                          'the new stack is mounted again; commit and push them, or pass --discard-new')
        self.phase(j, 'unimport-mounting')
        if not self.serving(wt, os.path.dirname(j['old_upper'])):
            if self.mount_state(wt) != 'absent':
                self.detach_and_wait(wt)
            self.clear_mountpoint(j, wt)
            self.mount_legacy(j, wt)
        imported = os.path.join(os.path.dirname(j['old_upper']), 'meta.imported.json')
        if os.path.exists(imported):
            os.rename(imported, os.path.join(os.path.dirname(j['old_upper']), 'meta.json'))
        if os.path.isdir(upper_dir):
            kept = f'{upper_dir}.unimported-{datetime.datetime.now():%Y%m%d-%H%M%S}'
            os.rename(upper_dir, kept)
            j['new_upper_kept'] = kept
        self.svc('unregister', name=name)
        self.phase(j, 'unimported')
        self.audit('unimport', name=name, discard_new=j.get('unimport_discard_new'), changed=len(changed),
                   new_upper_kept=j.get('new_upper_kept'))
        return f'{wt}: legacy stack back ({self.state_of(wt)}); the new upper is kept in {j.get("new_upper_kept")}'

    def recover_unimport(self, j):
        """An unimport interrupted at any step: abandoned while the new stack
        still serves the path, finished once it is frozen."""
        wt, upper_dir = j['worktree'], self.upper_dir(j['name'])
        phase = j['phase']
        if phase == 'unimporting':
            if self.serving(wt, upper_dir):
                self.phase(j, 'committed')
                return f'unimport abandoned (was unimporting); the new stack still serves {wt}'
            alive = [p for p in self.legacy_daemons({'old_upper': os.path.join(upper_dir, 'upper')})]
            if alive:
                raise Refusal(f'{wt} is {self.state_of(wt)}; the new daemon {alive} still serves copies elsewhere; '
                              'run recover again once it is gone')
            self.phase(j, 'unimport-frozen')
        return 'unimport finished: ' + self.unimport_finish(j)

    def verify_import(self, j):
        """Problems of a committed import as it is now (empty: confirmable)."""
        name, wt = j['name'], j['worktree']
        problems = []
        if not self.serving(wt, self.upper_dir(name)):
            problems.append(f'{wt} is not served by the new stack ({self.state_of(wt)})')
        rec = self.status(name)
        if rec['health'] != 'ok':
            problems.append(f'health {rec["health"]}')
        if name not in {e['name'] for e in self.svc('list') if e['uid'] == os.getuid()}:
            problems.append('not registered with the service')
        return problems

    def confirm(self, name):
        """The operator accepts an import after it is verified again: unimport
        is no longer offered, and the old upper may be deleted."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed':
                raise WtError(f'{name}: no committed import to confirm (phase {j and j["phase"]})')
            problems = self.verify_import(j)
            if problems:
                raise WtError(f'{name}: not confirmed: {"; ".join(problems)}')
            j['confirmed'] = datetime.datetime.now().isoformat(timespec='seconds')
            write_json(self.journal_path(name), j)
            self.audit('import-confirm', name=name)
            return (f'{name}: import confirmed; the old upper {os.path.dirname(j["old_upper"])} and the kept old '
                    f'lower {j.get("old_lower_kept")} may be deleted')
        finally:
            self.name_unlock(lock)

    def reclaim(self, name):
        """Delete what a CONFIRMED import keeps for unimport: the old upper and
        the hard-linked copy of the old lower.  Refused for any import not
        confirmed (unimport still needs them)."""
        lock = self.name_lock(name)
        try:
            j = self.journal(name)
            if j is None or j['phase'] != 'committed' or not j.get('confirmed'):
                raise WtError(f'{name}: the import is not confirmed (phase {j and j["phase"]}); '
                              '`worktree import PATH --confirm` first')
            gone = []
            for d in (os.path.dirname(j['old_upper']), j.get('old_lower_kept')):
                if d and os.path.isdir(d):
                    for dirpath, dirnames, _ in os.walk(d):  # overlay work dirs can be 000
                        for n in dirnames:
                            try:
                                os.chmod(os.path.join(dirpath, n), 0o700)
                            except OSError:
                                pass
                    shutil.rmtree(d)
                    gone.append(d)
            j['reclaimed'] = datetime.datetime.now().isoformat(timespec='seconds')
            write_json(self.journal_path(name), j)
            self.audit('reclaim', name=name, removed=gone)
            return f'{name}: removed {gone}'
        finally:
            self.name_unlock(lock)

    def import_names(self):
        if not os.path.isdir(self.uppers):
            return []
        return sorted(e[:-len('.import')] for e in os.listdir(self.uppers) if e.endswith('.import'))

    def import_(self, path, all_, legacy_cfg, forced_base, dry_run, jobs, published, detach_timeout=300):
        legacy = Legacy(legacy_cfg)
        self.legacy_root = legacy.worktree_root
        if self.standalone:
            # Dry run without a service: plan against a ref of the wt repository.
            env = None
            self.repo = legacy.repo
            tip = self.git('rev-parse', '--verify', f'{published}^{{commit}}').strip()
        else:
            if os.path.realpath(self.repo) != os.path.realpath(legacy.repo):
                raise WtError(f'the wt config manages {legacy.repo}, not {self.repo}; run from that repository')
            env = self.canonical_env()
            tip = self.info['published']
        if all_:
            wts = [legacy.path(n) for n in legacy.names()]
        else:
            wts = [os.path.abspath(path)]
        heads, results = {}, []
        for w in wts:
            if self.mount_state(w) != 'mounted':
                results.append({'worktree': w, 'verify': 'failed', 'error': f'{w} is not mounted'})
                continue
            try:
                heads[w] = self.git('rev-parse', 'HEAD', cwd=w).strip()
            except WtError as e:
                results.append({'worktree': w, 'verify': 'failed', 'error': str(e)})
        base = self.git('rev-parse', '--verify', f'{forced_base}^{{commit}}', env=env).strip() if forced_base else None
        plan, capacity = self.plan(heads, tip, env, base, legacy)
        print(json.dumps({'worktrees': len(wts), 'published': tip, 'dry_run': dry_run, **capacity}), flush=True)
        if capacity['shortfall_bytes'] > 0:
            raise Refusal(f'the plan needs {capacity["need_bytes"]} bytes ({capacity["lower_bytes"]} of new lower '
                          f'layers, {capacity["upper_bytes"]} of uppers and layer files) but {capacity["free_bytes"]} '
                          f'are free: short by {capacity["shortfall_bytes"]} bytes')
        if not dry_run:
            # Bases newest first: each older one then gets a reverse delta from
            # the chain after it instead of a new flat export.
            for b in capacity['bases_in_order']:
                self.svc('ensure', base=b)

        def one(w):
            try:
                return {**plan[w], **self.import_one(legacy, w, plan[w]['base'], env, dry_run, detach_timeout),
                        **({'verify': 'planned'} if dry_run else {})}
            except WtError as e:
                return {'worktree': w, 'base': plan[w]['base'], 'verify': 'failed', 'error': str(e)}
        with concurrent.futures.ThreadPoolExecutor(max(1, jobs)) as pool:
            results = list(pool.map(one, list(heads))) + results
        for rec in results:
            print(json.dumps(rec, sort_keys=True), flush=True)
        bases = sorted({r['base'] for r in results if r.get('base')})
        print(json.dumps({'total': len(results), 'failed': sum(r['verify'] == 'failed' for r in results),
                          'restaged': sum(1 for r in results if r.get('restaged')),
                          'stray': sum(len(r.get('stray') or []) for r in results),
                          'bases': len(bases),
                          'est_layer_bytes_total': sum(r.get('est_layer_bytes', 0) for r in results),
                          'layer_file_bytes_total': sum(r.get('layer_file_bytes', 0) for r in results)}),
              flush=True)
        return [r for r in results if r['verify'] == 'failed']

    def verify(self):
        bad = 0
        for rec in self.svc('verify'):
            print(json.dumps(rec, sort_keys=True))
        for n in self.names():
            rec = self.status(n)
            if rec['health'] != 'ok':
                bad += 1
                print(f'{n}: {rec["health"]}')
        return bad


def run_fuse(exe, lowers, upper, work, mountpoint, log_path, squash=False, threads=None, protect=None, trash=None,
             trash_max=None, lockfile=None):
    """Start a fuse-overlayfs daemon whose stdout/stderr go to LOG_PATH.

    Never pipes: the daemon outlives this call, and a pipe whose reader is gone
    makes its next diagnostic raise SIGPIPE and kill it -- the mount turns into
    a dead endpoint (measured 23:30 with fuse-overlayfs 1.18 started under
    capture_output).  LOWERS top first.  SQUASH shows every owner as the
    caller: the service owns the lowers, and over a service-owned 0644 lower
    every write fails with EACCES otherwise (measured 2026-12-04 22:22)."""
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    opts = f'lowerdir={":".join(lowers)}'
    if upper:
        opts += f',upperdir={upper},workdir={work}'
    if threads:
        opts += f',threads={threads}'
    if protect:
        # Every fork mount (protect marks one): a lower regular file is shown
        # as a file of its own (st_nlink 1, its own st_ino), so the blob
        # store's shared inodes are invisible to cp -a, tar and rsync -H.
        opts += ',protect=' + ':'.join(protect) + ',private_lower_links'
    if trash:
        opts += f',trash={trash}'
    if trash_max:
        opts += f',trash_max={trash_max}'
    if lockfile:
        opts += f',lockfile={lockfile}'
    if squash:
        opts += f',squash_to_uid={os.getuid()},squash_to_gid={os.getgid()}'
    with open(log_path, 'ab') as log:
        start = log.tell()
        p = subprocess.run([exe, '-o', opts, mountpoint], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
    if p.returncode:
        with open(log_path, 'rb') as log:
            log.seek(start)
            tail = log.read().decode(errors='replace').strip()
        if 'too many FUSE filesystems mounted' in tail:
            # The host's limit (gpt P3), not this worktree: name it and how
            # far it is reached; the caller may retry once mounts are gone.
            limit = 1000
            if os.path.exists('/etc/fuse.conf'):
                for line in open('/etc/fuse.conf'):
                    if line.split('#')[0].strip().startswith('mount_max'):
                        limit = int(line.split('=')[1])
            now = sum(1 for line in open('/proc/mounts') if line.split()[2].startswith('fuse'))
            raise Refusal(f'mounting {mountpoint}: the host allows {limit} FUSE mounts (mount_max in /etc/fuse.conf) '
                          f'and {now} are mounted; remove unused worktrees (worktree reap) or raise mount_max')
        raise WtError(f'{exe} on {mountpoint} failed ({p.returncode}): {tail}')


def test_barrier(name, phase):
    """Test hook (WT_TEST_REAP_BARRIER=DIR): announce DIR/NAME.PHASE.reached
    and wait for DIR/NAME.PHASE.release."""
    barrier = os.environ.get('WT_TEST_REAP_BARRIER')
    if not barrier:
        return
    open(os.path.join(barrier, f'{name}.{phase}.reached'), 'w').close()
    while not os.path.exists(os.path.join(barrier, f'{name}.{phase}.release')):
        time.sleep(0.05)


def write_json_text(path, text):
    """Replace PATH atomically with TEXT."""
    tmp = f'{path}.tmp-{os.getpid()}'
    with open(tmp, 'w') as f:
        f.write(text)
    os.rename(tmp, path)


def dir_bytes(path):
    total = 0
    for dirpath, _, filenames in os.walk(path):
        for fn in filenames:
            try:
                total += os.lstat(os.path.join(dirpath, fn)).st_blocks * 512
            except OSError:
                pass
    return total


def client_main(argv):
    ap = argparse.ArgumentParser(prog='build-snapshotter worktree', description=__doc__.split('\n')[0])
    ap.add_argument('--project')
    ap.add_argument('--repo')
    ap.add_argument('--uppers')
    ap.add_argument('--fuse')
    ap.add_argument('--allow-root', action='store_true', help='run as uid 0 (refused otherwise)')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('reclaim'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p = sub.add_parser('create'); p.add_argument('name'); p.add_argument('--base')
    p = sub.add_parser('remove'); p.add_argument('name'); p.add_argument('--discard', action='store_true')
    sub.add_parser('ls')
    p = sub.add_parser('status'); p.add_argument('name', nargs='?')
    p = sub.add_parser('recover'); p.add_argument('name', nargs='?')
    p = sub.add_parser('restore'); p.add_argument('name')
    p.add_argument('--at', type=int, help='rebuild from this engine-copy entry (worktree status lists them) instead of the newest')
    p = sub.add_parser('gitstate', help='record the git state of NAME (or --all) as an engine state (its own timer)')
    p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p = sub.add_parser('remount'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p.add_argument('--rechain', action='store_true', help='move onto a chain over the newest base when the view stays the same')
    p = sub.add_parser('unimport'); p.add_argument('name', nargs='?'); p.add_argument('--all', action='store_true')
    p.add_argument('--discard-new', action='store_true')
    sub.add_parser('verify')
    p = sub.add_parser('reap'); p.add_argument('--apply', action='store_true')
    p.add_argument('--mounts-only', action='store_true', help='only remount gone or dead mounts (cheap; every 60 s)')
    p = sub.add_parser('undelete'); p.add_argument('name'); p.add_argument('paths', nargs='*')
    p.add_argument('--orphan', help='restore from this parked orphan (worktree ls) instead of the trash')
    p = sub.add_parser('orphan-discard'); p.add_argument('orphan')
    p = sub.add_parser('reaper'); p.add_argument('what', choices=['install', 'print'])
    p.add_argument('--interval', default='15min')
    p.add_argument('--gitstate-interval', default='5min', help='engine git state sync period (default 5min)')
    p = sub.add_parser('import')
    p.add_argument('path', nargs='?')
    p.add_argument('--all', action='store_true')
    p.add_argument('--base')
    p.add_argument('--dry-run', action='store_true')
    p.add_argument('--jobs', type=int, default=8)
    p.add_argument('--wt-config', default=os.environ.get(
        'WT_CONFIG', os.path.expanduser('~/.config/overlay-worktree/config.json')))
    p.add_argument('--published', help='dry run without a project: plan against this ref of the wt repository')
    p.add_argument('--detach-timeout', type=float, default=300,
                   help='seconds to wait for the old daemon after the detach (default 300)')
    p.add_argument('--confirm', action='store_true',
                   help='accept committed imports (PATH or --all): unimport is no longer offered')
    args = ap.parse_args(argv)
    if args.cmd != 'import':
        args.published = None
    try:
        if args.cmd == 'import' and args.published is not None and not args.dry_run:
            raise WtError('--published is for --dry-run only (a real import needs the project)')
        c = Client(args)
        if c.project and args.cmd not in ('import',):
            try:
                c.report_lost_once()
            except (WtError, OSError) as e:
                print(f'worktree: reporting lost worktrees to the service failed: {e}', file=sys.stderr)
        if args.cmd == 'create':
            wt, base, chain = c.create(args.name, args.base)
            print(f'worktree={wt} base={base} chain={chain["chain"]} depth={len(chain["layers"])}')
        elif args.cmd == 'remove':
            c.remove(args.name, args.discard)
            print(f'removed {args.name}')
        elif args.cmd in ('ls', 'status'):
            names = [args.name] if getattr(args, 'name', None) else c.names()
            ps = c.info.get('project_state') or {}
            if args.cmd == 'ls' and ps.get('state') not in (None, 'up'):
                # R7: the project's runtime (restoring, restoring-failed with
                # the seed's error, down (runtime missing), state unknown).
                print(json.dumps({'project': c.project, 'health': ps['state'], 'detail': ps.get('detail', ''),
                                  'since': ps.get('time', '')}, sort_keys=True))
            if args.cmd == 'ls':
                when = c.info.get('store_lost_at') or 'an unknown time'
                for n, path, head in c.lost():
                    print(json.dumps({'name': n, 'health': f'lost (store cleared at {when})', 'worktree': path, 'head': head,
                                      'hint': f'its uncommitted work is lost; commits stay in the repository; '
                                              f'`worktree remove {n}` unregisters it (every commit only it records is kept as '
                                              f'refs/overlayfs-pipeline/lost/{n}/<oid12>)'}, sort_keys=True))
                for o in c.orphans():
                    print(json.dumps({'name': o, 'health': 'orphaned-upper', 'path': os.path.join(c.uppers, o),
                                      'hint': f'work a reaper froze while the name was re-created: worktree undelete NAME --orphan {o} [PATH...] restores it; worktree orphan-discard {o} deletes it'},
                                     sort_keys=True))
            bad = 0
            for n in names:
                rec = c.status(n)
                if ps.get('state') not in (None, 'up'):
                    rec['project_state'] = ps
                bad += rec['health'] not in ('ok', RESTORED)
                print(json.dumps(rec, sort_keys=True))
            return 1 if bad and args.cmd == 'status' else 0
        elif args.cmd == 'restore':
            print(json.dumps(c.restore(args.name, at=args.at), sort_keys=True))
        elif args.cmd == 'gitstate':
            if bool(args.all) == bool(args.name):
                raise WtError('gitstate takes either NAME or --all')
            failed = 0
            for n in (c.names() if args.all else [args.name]):
                try:
                    print(json.dumps(c.gitstate(n), sort_keys=True), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}, sort_keys=True), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'recover':
            for n in ([args.name] if args.name else sorted(set(c.names()) | set(c.import_names()))):
                print(f'{n}: {c.recover(n)}')
        elif args.cmd == 'remount':
            if bool(args.all) == bool(args.name):
                raise WtError('remount takes either NAME or --all')
            failed = 0
            for n in (c.names() if args.all else [args.name]):
                try:
                    print(json.dumps({'name': n, 'result': c.remount(n, args.rechain)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'reclaim':
            if bool(args.all) == bool(args.name):
                raise WtError('reclaim takes either NAME or --all')
            names = c.import_names() if args.all else [args.name]
            failed = 0
            for n in names:
                j = c.journal(n) or {}
                if args.all and (j.get('reclaimed') or j.get('phase') != 'committed' or not j.get('confirmed')):
                    # --all reclaims confirmed imports only: a failed import
                    # (rolled back or stuck in any phase), an unconfirmed or
                    # an unimported one keeps everything.
                    print(json.dumps({'name': n, 'skipped': 'reclaimed' if j.get('reclaimed') else
                                      f'not confirmed (phase {j.get("phase")})'}), flush=True)
                    continue
                try:
                    print(json.dumps({'name': n, 'result': c.reclaim(n)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'unimport':
            if bool(args.all) == bool(args.name):
                raise WtError('unimport takes either NAME or --all')
            names = [n for n in c.import_names() if (c.journal(n) or {}).get('phase') == 'committed'] \
                if args.all else [args.name]
            failed = 0
            for n in names:
                try:
                    print(json.dumps({'name': n, 'result': c.unimport(n, args.discard_new)}), flush=True)
                except WtError as e:
                    failed += 1
                    print(json.dumps({'name': n, 'error': str(e)}), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'undelete':
            for rel in c.undelete(args.name, args.paths, orphan=args.orphan):
                print(rel)
            return 0
        elif args.cmd == 'orphan-discard':
            c.discard_orphan(args.orphan)
            print(f'discarded {args.orphan}')
            return 0
        elif args.cmd == 'reap':
            failed = 0
            for entry in (c.reap_mounts(args.apply) if args.mounts_only else c.reap(args.apply)):
                failed += 'error' in entry
                print(json.dumps(entry, sort_keys=True), flush=True)
            return 1 if failed else 0
        elif args.cmd == 'reaper':
            units = c.reaper_units(args.interval, gitstate_interval=args.gitstate_interval)
            if args.what == 'print':
                for unit, service, timer in units:
                    print(f'# {unit}.service\n{service}\n# {unit}.timer\n{timer}')
                return 0
            d = os.path.join(os.environ.get('XDG_CONFIG_HOME') or os.path.expanduser('~/.config'), 'systemd', 'user')
            os.makedirs(d, exist_ok=True)
            for unit, service, timer in units:
                for ext, text in (('service', service), ('timer', timer)):
                    write_json_text(os.path.join(d, f'{unit}.{ext}'), text)
                r = subprocess.run(['systemctl', '--user', 'enable', '--now', f'{unit}.timer'], capture_output=True, text=True)
                if r.returncode:
                    raise WtError(f'systemctl --user enable --now {unit}.timer failed: {r.stderr.strip()}')
                print(f'{unit}.timer enabled ({d})')
            return 0
        elif args.cmd == 'verify':
            return 1 if c.verify() else 0
        elif args.cmd == 'import':
            if bool(args.all) == bool(args.path):
                raise WtError('import takes either PATH or --all')
            if args.confirm:
                # Every name is verified again; any import not committed (or
                # failing verification) is reported and makes the exit 1.
                names = c.import_names() if args.all else [Legacy(args.wt_config).name_of(os.path.abspath(args.path))]
                failed = 0
                for n in names:
                    j = c.journal(n) or {}
                    if args.all and j.get('phase') in ('rolled-back', 'unimported') or j.get('confirmed'):
                        print(json.dumps({'name': n, 'phase': j.get('phase'), 'confirmed': j.get('confirmed')}))
                        continue
                    try:
                        print(json.dumps({'name': n, 'result': c.confirm(n)}), flush=True)
                    except WtError as e:
                        failed += 1
                        print(json.dumps({'name': n, 'phase': j.get('phase'), 'error': str(e)}), flush=True)
                print(json.dumps({'confirm_total': len(names), 'failed': failed}))
                return 1 if failed else 0
            failed = c.import_(args.path, args.all, args.wt_config, args.base, args.dry_run, args.jobs,
                               args.published, args.detach_timeout)
            return 1 if failed else 0
        return 0
    except Refusal as e:
        print(f'worktree: {e}', file=sys.stderr)
        return 75
    except WtError as e:
        print(f'worktree: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'service':
        sys.exit(service_main(sys.argv[2:]))
    if len(sys.argv) > 1 and sys.argv[1] == 'client':
        sys.exit(client_main(sys.argv[2:]))
    print('usage: worktree.py service OP ... | client CMD ...', file=sys.stderr)
    sys.exit(2)
